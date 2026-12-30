/*
 * host_pc/dw8_combat_bot.h
 *
 * Phase C M3.8 (WP-C7 / P0-06b §8.5 / P1-19 / RT-C08 / RT-C09):
 * Host-only autonomous deterministic Combat Bot, moveset scheduler,
 * post-victory Battle Results -> Free Mode Prep multi-battle loop controller,
 * skeleton NaN/Inf & 4x oversampled audio true-peak (dBTP) monitors,
 * and single-process 10-battle RSS soak JSONL / `[RSS_SOAK]` telemetry writer.
 *
 * CRITICAL RT-C08:
 *   - 100% physically isolated from `libdw8_runtime*`, `m1..m4`, `PGO_*`,
 *     and all Android builds (`DW8_TEST_AUTOMATION` hard-locked to 0 on Android).
 *   - Every exported symbol uses the mandatory `dw8_combat_` prefix.
 */
#ifndef DW8_COMBAT_BOT_H
#define DW8_COMBAT_BOT_H

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include <stddef.h>
#include <stdint.h>
#include "dw8_mem_scan.h"
#include "dw8_nav_bot.h"
#include "dw8_test_bot.h"

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(DW8_COMBAT_BOT_IMPLEMENTATION) && (defined(__GNUC__) || defined(__clang__))
#define DW8_COMBAT_API __attribute__((weak))
#else
#define DW8_COMBAT_API
#endif

/* Live-verified Launch.exe (0x00AAF2C8) default P1 DirectInput DIK_* scancodes */
#define DW8_COMBAT_DIK_ESCAPE          0x01u
#define DW8_COMBAT_DIK_CMD_LEFT        0x02u /* '1' Bodyguard Cmd Left */
#define DW8_COMBAT_DIK_CMD_UP          0x03u /* '2' Bodyguard Cmd Up */
#define DW8_COMBAT_DIK_CMD_RIGHT       0x04u /* '3' Bodyguard Cmd Right */
#define DW8_COMBAT_DIK_CMD_DOWN        0x10u /* 'Q' Bodyguard Cmd Down */
#define DW8_COMBAT_DIK_MOVE_UP         0x11u /* 'W' Move Forward */
#define DW8_COMBAT_DIK_CAM_RESET       0x13u /* 'R' Camera Reset / Lock */
#define DW8_COMBAT_DIK_CAM_UP          0x14u /* 'T' Camera Pitch Up */
#define DW8_COMBAT_DIK_CHARGE_ATK      0x17u /* 'I' Charge Attack / EX1 / EX2 */
#define DW8_COMBAT_DIK_SWITCH_WPN      0x18u /* 'O' Weapon Switch (R1 / 易武) */
#define DW8_COMBAT_DIK_RETURN          0x1Cu /* Enter (UI Confirm) */
#define DW8_COMBAT_DIK_MOVE_LEFT       0x1Eu /* 'A' Move Left */
#define DW8_COMBAT_DIK_MOVE_DOWN       0x1Fu /* 'S' Move Backward */
#define DW8_COMBAT_DIK_MOVE_RIGHT      0x20u /* 'D' Move Right */
#define DW8_COMBAT_DIK_CAM_LEFT        0x21u /* 'F' Camera Yaw Left */
#define DW8_COMBAT_DIK_CAM_DOWN        0x22u /* 'G' Camera Pitch Down */
#define DW8_COMBAT_DIK_CAM_RIGHT       0x23u /* 'H' Camera Yaw Right */
#define DW8_COMBAT_DIK_NORMAL_ATK      0x24u /* 'J' Normal Attack (N1..N6) */
#define DW8_COMBAT_DIK_MUSOU           0x26u /* 'L' Musou Attack / UI Cancel */
#define DW8_COMBAT_DIK_GUARD           0x2Au /* 'LSHIFT' Guard / Strafe (L1) */
#define DW8_COMBAT_DIK_JUMP            0x32u /* 'M' Jump / UI Confirm */
#define DW8_COMBAT_DIK_RAGE            0x34u /* '.' Rage Awakening (R2 / 觉醒) */
#define DW8_COMBAT_DIK_SPACE           0x39u /* Space (Skip FMV / Cutscene) */
#define DW8_COMBAT_DIK_F1              0x3Bu /* F1 (UI Start / Skip 3D Cutscene Prompt) */
#define DW8_COMBAT_DIK_UI_LEFT         0xCBu /* Left Arrow (UI Select Yes on Skip Prompt) */

/* Verified Battle Results UI controller vtable VA (`战斗结果`, ImageBase=0x00400000) */
#define DW8_COMBAT_SCREEN_RESULTS      0x00A154C0u

/* Default frame budgets (60 fps) */
#define DW8_COMBAT_CYCLE_FRAMES        880u  /* 1 complete 21-bit moveset loop */
#define DW8_COMBAT_DEFAULT_FRAMES      1000u /* 16.67 s patrol budget (900..1200) */
#define DW8_COMBAT_BENCHMARK_FRAMES    3600u /* 60.0 s benchmark budget (3600..5400) */
#define DW8_COMBAT_CAMERA_360_FRAMES   180u  /* >= 3.0 s continuous yaw = >= 360 deg */
#define DW8_COMBAT_RESULTS_TIMEOUT     2400u /* Max frames from force_victory -> Prep */
#define DW8_COMBAT_MAX_SOAK_BATTLES    64u

/* Moveset execution bitmask (`moves_executed`, 21 required bits) */
#define DW8_COMBAT_MOVE_N1             (1u << 0)
#define DW8_COMBAT_MOVE_N2             (1u << 1)
#define DW8_COMBAT_MOVE_N3             (1u << 2)
#define DW8_COMBAT_MOVE_N4             (1u << 3)
#define DW8_COMBAT_MOVE_N5             (1u << 4)
#define DW8_COMBAT_MOVE_N6             (1u << 5)
#define DW8_COMBAT_MOVE_C1             (1u << 6)
#define DW8_COMBAT_MOVE_C2             (1u << 7)
#define DW8_COMBAT_MOVE_C3             (1u << 8)
#define DW8_COMBAT_MOVE_C4             (1u << 9)
#define DW8_COMBAT_MOVE_C5             (1u << 10)
#define DW8_COMBAT_MOVE_C6             (1u << 11)
#define DW8_COMBAT_MOVE_EX1            (1u << 12)
#define DW8_COMBAT_MOVE_EX2            (1u << 13)
#define DW8_COMBAT_MOVE_WEAPON_SWITCH  (1u << 14) /* 易武攻击 + 易武反击 (Switch Counter) */
#define DW8_COMBAT_MOVE_STORM_RUSH     (1u << 15) /* 暴风连击 (Storm Rush) */
#define DW8_COMBAT_MOVE_MUSOU_GROUND   (1u << 16) /* 地面无双 1 (Ground Musou 1) */
#define DW8_COMBAT_MOVE_MUSOU_AERIAL   (1u << 17) /* 空中无双 (Aerial Musou) */
#define DW8_COMBAT_MOVE_MUSOU_R1       (1u << 18) /* R1+无双 / 无双 2 (Musou 2) */
#define DW8_COMBAT_MOVE_TRUE_RAGE      (1u << 19) /* 觉醒 -> 真觉醒乱舞 (True Rage Musou) */
#define DW8_COMBAT_MOVE_CAMERA_360     (1u << 20) /* 360-degree camera yaw sweep */

#define DW8_COMBAT_MOVE_N_ALL_MASK     0x0000003Fu
#define DW8_COMBAT_MOVE_C_ALL_MASK     0x00000FC0u
#define DW8_COMBAT_MOVE_EX_ALL_MASK    0x00003000u
#define DW8_COMBAT_MOVE_MUSOU_ALL_MASK 0x00070000u
#define DW8_COMBAT_MOVE_ALL_MASK       0x001FFFFFu

typedef enum dw8_combat_phase {
    DW8_COMBAT_PHASE_IDLE            = 0,
    DW8_COMBAT_PHASE_WAIT_BATTLE     = 1,
    DW8_COMBAT_PHASE_ACTIVE_COMBAT   = 2,
    DW8_COMBAT_PHASE_TRIGGER_VICTORY = 3,
    DW8_COMBAT_PHASE_RESULTS_RETURN  = 4,
    DW8_COMBAT_PHASE_DONE            = 5,
    DW8_COMBAT_PHASE_NAV_FAIL        = 6
} dw8_combat_phase_t;

typedef enum dw8_combat_verdict {
    DW8_COMBAT_VERDICT_IDLE        = 0,
    DW8_COMBAT_VERDICT_IN_PROGRESS = 1,
    DW8_COMBAT_VERDICT_PASS        = 2,
    DW8_COMBAT_VERDICT_NAV_FAIL    = 3
} dw8_combat_verdict_t;

typedef struct dw8_combat_roster_entry {
    uint32_t stage_id;
    uint32_t officer_id;
    uint32_t weapon_id_0;
    uint32_t weapon_id_1;
    uint32_t difficulty;
} dw8_combat_roster_entry_t;

/* Exact battle-boundary soak record audited by `tools/sim/audit_rss_soak.py` */
typedef struct dw8_combat_soak_record {
    uint32_t battle_idx;            /* 1-indexed (1..N) */
    uint32_t stage_id;
    uint32_t officer_id;
    uint32_t weapon_id_0;
    uint32_t weapon_id_1;
    double   rss_mib;               /* /proc/self/status VmRSS in MiB */
    double   vhwm_mib;              /* /proc/self/status VmHWM in MiB */
    uint64_t madv_dontneed_calls;   /* general + stream pool MADV_DONTNEED calls */
    uint64_t madv_dontneed_bytes;   /* general + stream pool MADV_DONTNEED bytes */
    uint64_t skeleton_nan_count;    /* VS constant NaN/Inf floats observed in battle */
    double   audio_true_peak_dbtp;  /* 4x oversampled master bus true-peak dBTP */
    uint64_t audio_clipped_samples; /* Master bus clipped samples in battle */
    uint32_t peak_draws;            /* Peak per-frame draw calls during battle */
    uint32_t ko_count;              /* Player K.O. count reached during battle */
    uint32_t combat_frames;         /* Active 3D combat frames executed */
    uint32_t moves_executed;        /* Bitmask (DW8_COMBAT_MOVE_ALL_MASK = 0x1FFFFF) */
    uint32_t transition_frame;      /* Host frame at post-battle stage transition */
} dw8_combat_soak_record_t;

typedef struct dw8_combat_observation {
    uint32_t frame;
    int      nav_ready;
    int      in_active_battle;
    int      world_3d_ready;
    int      dshow_playing;
    uint32_t battle_result_state;
    int      ui_screen_ok;
    uint32_t ui_screen_id;
    int      menu_cursor_ok;
    uint32_t menu_cursor;
    int      dialog_ok;
    uint32_t dialog_active;
    uint32_t last_draws;
    uint32_t stage_id;
    uint32_t officer_id;
    uint32_t ko_count;
} dw8_combat_observation_t;

/* Pluggable I/O callbacks (NULL fields default to live guest runtime & Linux /proc) */
typedef struct dw8_combat_io {
    void *user_data;
    int  (*observe)(void *user_data,
                    const dw8_mem_scan_symbol_table_t *symtab,
                    uint32_t frame,
                    dw8_combat_observation_t *out_obs);
    void (*inject_key)(void *user_data, uint8_t dik_code, int down);
    void (*inject_axis)(void *user_data, int axis_idx, int16_t value);
    int  (*force_victory)(void *user_data);
    int  (*rearm_next_battle)(void *user_data,
                              const dw8_nav_prep_targets_t *next_prep,
                              uint32_t current_frame,
                              uint32_t nav_timeout_frames);
    void (*sample_telemetry)(void *user_data,
                             uint32_t battle_idx,
                             dw8_combat_soak_record_t *inout_rec);
    void (*request_clean_exit)(void *user_data, uint32_t exit_at_frame);
} dw8_combat_io_t;

typedef struct dw8_combat_config {
    int                        enabled;
    uint32_t                   combat_frames_per_battle; /* default 1000 */
    uint32_t                   soak_battles;             /* default 1; 10 for RSS soak */
    uint32_t                   results_timeout_frames;   /* default 2400 */
    uint32_t                   per_battle_nav_timeout;   /* default 2400 */
    uint32_t                   results_cooldown_frames;  /* clamped >= 6 */
    uint32_t                   results_hold_frames;      /* default 4 */
    int                        strict_exit_on_fail;
    int                        skip_force_victory;       /* 1 for 3D Ambition Camp facility tours */
    uint32_t                   min_exit_frame;           /* never exit before scheduled --dump-frame */
    int                        has_initial_override;
    dw8_combat_roster_entry_t  initial_override;
    const char                *symbols_json_path;
    const char                *rss_soak_jsonl_path;
    const char                *status_json_path;
    dw8_combat_io_t            io;
} dw8_combat_config_t;

typedef struct dw8_combat_status {
    dw8_combat_verdict_t verdict;
    dw8_combat_phase_t   phase;
    uint32_t             target_battles;
    uint32_t             battles_completed;
    uint32_t             current_battle_idx;
    uint32_t             current_combat_frames;
    uint32_t             current_moves_executed;
    uint32_t             cumulative_moves_executed;
    uint32_t             camera_yaw_frames;
    uint32_t             force_victory_calls;
    uint32_t             results_keys_injected;
    uint32_t             last_frame;
    uint32_t             last_ui_screen_id;
    uint32_t             last_battle_result_state;
    char                 reason[192];
} dw8_combat_status_t;

typedef struct dw8_combat_bot {
    int                         initialized;
    dw8_combat_config_t         cfg;
    dw8_mem_scan_symbol_table_t symtab;
    int                         symtab_loaded;
    dw8_combat_status_t         status;

    /* Key state table so we emit clean edge transitions and release all keys on phase exit */
    uint8_t                     held_keys[256];
    int16_t                     held_rx_axis;

    /* Per-battle tracking */
    dw8_combat_roster_entry_t   cur_target;
    uint32_t                    battle_enter_frame;
    uint32_t                    battle_peak_draws;
    uint32_t                    battle_max_ko;
    uint32_t                    low_draw_cutscene_streak;
    uint32_t                    victory_phase_enter_frame;
    uint32_t                    results_next_press_frame;
    uint32_t                    results_release_frame;
    uint8_t                     results_active_dik;
    int                         results_key_down;
    uint32_t                    results_press_seq;
    uint32_t                    dialog_persist_frames;
    uint32_t                    prep_return_stable_frames;
    int                         soak_file_truncated;
    uint8_t                     intro_pause_detected;

    dw8_combat_soak_record_t    records[DW8_COMBAT_MAX_SOAK_BATTLES];
    size_t                      record_count;
} dw8_combat_bot_t;

/* Weak runtime telemetry & multi-battle hooks (defined under DW8_TEST_AUTOMATION=1) */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern float    dw8_combat_audio_eval_true_peak_block(float hist[][12],
                                                                            uint32_t hist_ch_cap,
                                                                            const float *interleaved,
                                                                            uint32_t frames,
                                                                            uint32_t channels);
__attribute__((weak)) extern void     dw8_combat_audio_reset_battle_stats(void);
__attribute__((weak)) extern void     dw8_combat_audio_get_battle_stats(float *out_true_peak_dbtp,
                                                                        uint64_t *out_clipped_samples,
                                                                        uint64_t *out_blocks_processed);
__attribute__((weak)) extern uint64_t dw8_combat_d3d9_scan_vs_floats(const float *data,
                                                                     size_t float_count);
__attribute__((weak)) extern uint64_t dw8_combat_d3d9_get_skeleton_nan_count(void);
__attribute__((weak)) extern uint64_t dw8_combat_d3d9_get_and_reset_skeleton_nan_count(void);
__attribute__((weak)) extern int      dw8_nav_global_rearm_next_battle(const dw8_nav_prep_targets_t *next_prep,
                                                                       uint32_t current_frame,
                                                                       uint32_t per_battle_timeout_frames);
__attribute__((weak)) extern void     dw8_cheat_rearm_for_next_battle(void);
__attribute__((weak)) extern void     dw8_combat_vk_request_post_present_drain(uint32_t frames);
__attribute__((weak)) extern void     dw8_combat_vk_enable_soak_mmap_shadows(int enable);
#endif

/* Roster & formatting helpers */
DW8_COMBAT_API const char *dw8_combat_phase_name(dw8_combat_phase_t phase);
DW8_COMBAT_API const char *dw8_combat_verdict_name(dw8_combat_verdict_t v);
DW8_COMBAT_API void        dw8_combat_get_roster_entry(uint32_t battle_idx_1based,
                                                       dw8_combat_roster_entry_t *out_entry);

/* Skeleton NaN/Inf float scanner & JSONL writer (directly unit-testable) */
DW8_COMBAT_API uint64_t dw8_combat_scan_bone_floats(const float *floats, size_t float_count);
DW8_COMBAT_API uint64_t dw8_combat_get_skeleton_nan_total(void);
DW8_COMBAT_API void     dw8_combat_reset_skeleton_nan_total(void);
DW8_COMBAT_API int      dw8_combat_read_proc_rss_mib(double *out_rss_mib, double *out_vhwm_mib);
DW8_COMBAT_API int      dw8_combat_format_soak_jsonl_line(const dw8_combat_soak_record_t *rec,
                                                          char *out_buf,
                                                          size_t out_cap);
DW8_COMBAT_API int      dw8_combat_append_soak_jsonl(const char *jsonl_path,
                                                     const dw8_combat_soak_record_t *rec,
                                                     int truncate_first);

/* Standalone Combat Bot instance API */
DW8_COMBAT_API void                 dw8_combat_config_set_defaults(dw8_combat_config_t *cfg);
DW8_COMBAT_API int                  dw8_combat_bot_init(dw8_combat_bot_t *bot,
                                                        const dw8_combat_config_t *cfg,
                                                        const dw8_mem_scan_symbol_table_t *preloaded_symtab);
DW8_COMBAT_API void                 dw8_combat_bot_destroy(dw8_combat_bot_t *bot);
DW8_COMBAT_API dw8_combat_verdict_t dw8_combat_bot_step(dw8_combat_bot_t *bot, uint32_t frame);
DW8_COMBAT_API void                 dw8_combat_bot_get_status(const dw8_combat_bot_t *bot,
                                                              dw8_combat_status_t *out_status);
DW8_COMBAT_API size_t               dw8_combat_bot_get_records(const dw8_combat_bot_t *bot,
                                                               dw8_combat_soak_record_t *out_recs,
                                                               size_t max_recs);
DW8_COMBAT_API int                  dw8_combat_bot_write_status_json(const dw8_combat_bot_t *bot,
                                                                     const char *json_path);

/* Global Host singleton hooks (wired into host_pc/main.c & runtime/input/dinput8_shim.c) */
DW8_COMBAT_API int  dw8_combat_global_configure(const dw8_combat_config_t *cfg);
DW8_COMBAT_API int  dw8_combat_global_configure_from_env(void);
DW8_COMBAT_API int  dw8_combat_global_is_active(void);
DW8_COMBAT_API void dw8_combat_global_on_tick(uint32_t frame);
DW8_COMBAT_API void dw8_combat_global_get_status(dw8_combat_status_t *out_status);
DW8_COMBAT_API int  dw8_combat_global_finalize(void);
DW8_COMBAT_API void dw8_combat_global_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_COMBAT_BOT_H */
