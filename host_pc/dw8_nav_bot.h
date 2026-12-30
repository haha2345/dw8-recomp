/*
 * host_pc/dw8_nav_bot.h
 *
 * Phase C M3.6 (WP-C5 / ERR-C01 / ERR-C03 / D-20 / RT-C08 / RT-C09):
 * Host-only two-stage closed-loop menu navigator & pre-battle preparation
 * slot direct injector for DW8XLCE:
 *
 *   - Stage 1 (Closed-Loop Menu State Machine):
 *     Reads {ui_screen_id, menu_cursor, dialog_active, game_mode, dshow_playing}
 *     from verified guest symbols (tests/fixtures/dw8_guest_symbols.json) via
 *     dw8_probe_safe_rd* with mandatory >= 6-frame key cooldown, auto-skips
 *     FMVs/title prompts, auto-recovers from cursor offset & unexpected
 *     confirmation dialogs, 100% blocks Confirm on "Exit Game" slot, and
 *     navigates cleanly into the target mode's pre-battle preparation screen.
 *
 *   - Stage 2 (D-20 / RT-C09 Prep-Screen Slot Direct Write):
 *     On reaching the preparation screen, directly writes target
 *     {selected_stage_id, selected_officer_id, selected_weapon_id[0..1], difficulty}
 *     via guarded safe writes, verifies readback, aligns cursor to "Start Battle"
 *     (slot 6 on Free Mode Battle Preparation), and confirms to enter real 3D
 *     gameplay through the authentic loading chain.
 *
 *   - Strict NAV_FAIL Isolation:
 *     If target state is not reached within nav_timeout_frames, emits structured
 *     NAV_FAIL status with exact last {ui_screen_id, menu_cursor, dialog_active, frame}
 *     — NEVER fakes PASS.
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds; active ONLY
 * when compiled with -DDW8_TEST_AUTOMATION=1. Every exported symbol uses
 * the mandatory `dw8_nav_` prefix.
 */
#ifndef DW8_NAV_BOT_H
#define DW8_NAV_BOT_H

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include <stddef.h>
#include <stdint.h>
#include "dw8_mem_scan.h"

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(DW8_NAV_BOT_IMPLEMENTATION) && (defined(__GNUC__) || defined(__clang__))
#define DW8_NAV_API __attribute__((weak))
#else
#define DW8_NAV_API
#endif

#define DW8_NAV_MIN_COOLDOWN_FRAMES      6u
#define DW8_NAV_DEFAULT_COOLDOWN_FRAMES  12u
#define DW8_NAV_DEFAULT_HOLD_FRAMES      4u
#define DW8_NAV_DEFAULT_TIMEOUT_FRAMES   2400u

/* Empirically verified Launch.exe (ImageBase=0x00400000, no ASLR) UI screen vtables & slots */
#define DW8_NAV_SCREEN_MAIN_MENU         0x00A15324u
#define DW8_NAV_SCREEN_STORY_MENU        0x00A15358u
#define DW8_NAV_SCREEN_STORY_PREP        0x00A14F24u
#define DW8_NAV_SCREEN_FREE_PREP         0x00A14A74u
#define DW8_NAV_SCREEN_CHALLENGE         0x00A19ADCu
#define DW8_NAV_SCREEN_CHALLENGE_RES     0x00A1AADCu
#define DW8_NAV_SCREEN_GALLERY           0x00A175BCu
#define DW8_NAV_MAIN_MENU_EXIT_SLOT      8u
#define DW8_NAV_FREE_PREP_START_SLOT     6u

/* Standard DirectInput DIK_* scancodes used by DW8 PC menu & battle UI */
#define DW8_NAV_DIK_ESCAPE               0x01u
#define DW8_NAV_DIK_1                    0x02u /* Default P1 D-Pad Left (0x00AAF660) */
#define DW8_NAV_DIK_RETURN               0x1Cu
#define DW8_NAV_DIK_W                    0x11u
#define DW8_NAV_DIK_A                    0x1Eu
#define DW8_NAV_DIK_S                    0x1Fu
#define DW8_NAV_DIK_D                    0x20u
#define DW8_NAV_DIK_I                    0x17u
#define DW8_NAV_DIK_J                    0x24u
#define DW8_NAV_DIK_K                    0x25u
#define DW8_NAV_DIK_L                    0x26u
#define DW8_NAV_DIK_M                    0x32u /* Default P1 CONFIRM / JUMP (0x00AAF390) */
#define DW8_NAV_DIK_SPACE                0x39u
#define DW8_NAV_DIK_F1                   0x3Bu /* Default P1 START (Skip 3D Event Cutscene / Pause) */
#define DW8_NAV_DIK_UP                   0xC8u
#define DW8_NAV_DIK_LEFT                 0xCBu
#define DW8_NAV_DIK_RIGHT                0xCDu
#define DW8_NAV_DIK_DOWN                 0xD0u

typedef enum dw8_nav_goal {
    DW8_NAV_GOAL_NONE = 0,
    DW8_NAV_GOAL_MAIN_MENU,
    DW8_NAV_GOAL_STORY_PREP,
    DW8_NAV_GOAL_STORY_BATTLE,
    DW8_NAV_GOAL_FREE_PREP,
    DW8_NAV_GOAL_FREE_BATTLE,
    DW8_NAV_GOAL_AMBITION_PREP,
    DW8_NAV_GOAL_AMBITION_BATTLE,
    DW8_NAV_GOAL_CHALLENGE_PREP,
    DW8_NAV_GOAL_CHALLENGE_BATTLE,
    DW8_NAV_GOAL_GALLERY,
    DW8_NAV_GOAL_S6_TOUR
} dw8_nav_goal_t;

typedef enum dw8_nav_verdict {
    DW8_NAV_VERDICT_IDLE        = 0,
    DW8_NAV_VERDICT_IN_PROGRESS = 1,
    DW8_NAV_VERDICT_PASS        = 2,
    DW8_NAV_VERDICT_NAV_FAIL    = 3
} dw8_nav_verdict_t;

typedef struct dw8_nav_prep_targets {
    int      has_stage_id;
    uint32_t stage_id;
    int      has_officer_id;
    uint32_t officer_id;
    int      has_weapon_0;
    uint32_t weapon_id_0;
    int      has_weapon_1;
    uint32_t weapon_id_1;
    int      has_difficulty;
    uint32_t difficulty;
    int      two_player_split;
} dw8_nav_prep_targets_t;

typedef struct dw8_nav_observation {
    uint32_t frame;
    int      ui_screen_ok;
    uint32_t ui_screen_id;
    int      top_scene_ok;
    uint32_t top_scene_id;
    int      substate_ok;
    uint32_t screen_substate;
    int      menu_cursor_ok;
    uint32_t menu_cursor;
    int      dialog_ok;
    uint32_t dialog_active;
    int      game_mode_ok;
    uint32_t game_mode;
    int      dshow_playing;
    int      world_3d_ready;
    uint32_t last_draws;
    int      story_level_ok;
    uint32_t story_level;
    int      story_faction_ok;
    uint32_t story_faction_cursor;
    int      battle_state_ok;
    uint32_t battle_result_state;
} dw8_nav_observation_t;

/* Optional pluggable I/O hooks (NULL fields fall back to live guest runtime) */
typedef struct dw8_nav_io {
    void *user_data;
    int  (*observe)(void *user_data,
                    const dw8_mem_scan_symbol_table_t *symtab,
                    uint32_t frame,
                    dw8_nav_observation_t *out_obs);
    void (*inject_key)(void *user_data, uint8_t dik_code, int down);
    int  (*write_prep_slots)(void *user_data,
                             const dw8_mem_scan_symbol_table_t *symtab,
                             const dw8_nav_prep_targets_t *targets);
} dw8_nav_io_t;

typedef struct dw8_nav_config {
    dw8_nav_goal_t         goal;
    const char            *symbols_json_path;
    const char            *status_json_path;
    uint32_t               nav_timeout_frames;
    uint32_t               cooldown_frames; /* strictly clamped to >= 6 */
    uint32_t               hold_frames;
    uint32_t               main_menu_screen_id;
    uint32_t               main_menu_exit_slot;
    uint32_t               prep_screen_id;
    uint32_t               prep_start_slot;
    uint32_t               s6_challenge_hold_frames;
    uint32_t               combat_min_draws;
    int                    strict_exit_on_fail;
    int                    post_battle_patrol;
    dw8_nav_prep_targets_t prep;
    dw8_nav_io_t           io;
} dw8_nav_config_t;

typedef struct dw8_nav_status {
    dw8_nav_verdict_t verdict;
    dw8_nav_goal_t    goal;
    uint32_t          last_frame;
    uint32_t          reached_frame;
    uint32_t          last_ui_screen_id;
    uint32_t          last_menu_cursor;
    uint32_t          last_dialog_active;
    uint32_t          last_game_mode;
    int               last_dshow_playing;
    uint32_t          last_draws;
    uint32_t          keys_injected;
    uint32_t          cursor_corrections;
    uint32_t          dialogs_dismissed;
    uint32_t          exit_confirm_blocked;
    int               prep_reached;
    int               prep_slots_written;
    char              reason[192];
} dw8_nav_status_t;

typedef struct dw8_nav_bot {
    int                         initialized;
    dw8_nav_config_t            cfg;
    dw8_mem_scan_symbol_table_t symtab;
    int                         symtab_loaded;
    dw8_nav_status_t            status;

    /* Key press/hold/cooldown state */
    int      active_key_down;
    uint8_t  active_dik;
    uint32_t release_frame;
    uint32_t next_allowed_press_frame;

    /* Stage progression & stability counters */
    uint32_t prev_screen_id;
    uint32_t prev_top_scene_id;
    uint32_t screen_stable_frames;
    uint32_t stage_substep;
    uint32_t substep_enter_frame;
    uint32_t confirm_fires_on_screen;
    int      entered_mode_from_main;
    uint32_t opening_cutscene_skip_step;
} dw8_nav_bot_t;

/* Goal name parsing & formatting */
DW8_NAV_API const char *dw8_nav_goal_name(dw8_nav_goal_t goal);
DW8_NAV_API int         dw8_nav_parse_goal(const char *s, dw8_nav_goal_t *out_goal);
DW8_NAV_API const char *dw8_nav_verdict_name(dw8_nav_verdict_t v);

/* Standalone bot instance API (used by unit tests & global host instance) */
DW8_NAV_API void dw8_nav_config_set_defaults(dw8_nav_config_t *cfg);
DW8_NAV_API int  dw8_nav_bot_init(dw8_nav_bot_t *bot,
                                  const dw8_nav_config_t *cfg,
                                  const dw8_mem_scan_symbol_table_t *preloaded_symtab);
DW8_NAV_API void dw8_nav_bot_destroy(dw8_nav_bot_t *bot);
DW8_NAV_API int  dw8_nav_bot_is_exit_game_slot(const dw8_nav_bot_t *bot,
                                               uint32_t ui_screen_id,
                                               uint32_t menu_cursor);
DW8_NAV_API int  dw8_nav_bot_request_key(dw8_nav_bot_t *bot,
                                         uint32_t frame,
                                         uint8_t dik_code,
                                         uint32_t ui_screen_id,
                                         uint32_t menu_cursor,
                                         const char *tag);
DW8_NAV_API dw8_nav_verdict_t dw8_nav_bot_step(dw8_nav_bot_t *bot, uint32_t frame);
DW8_NAV_API void dw8_nav_bot_get_instance_status(const dw8_nav_bot_t *bot,
                                                 dw8_nav_status_t *out_status);
DW8_NAV_API int  dw8_nav_bot_write_status_json(const dw8_nav_status_t *st,
                                               const char *json_path);

/* Global host runtime singleton hooks (wired into host_pc/main.c & dinput8_shim.c) */
DW8_NAV_API int  dw8_nav_global_configure(const dw8_nav_config_t *cfg);
DW8_NAV_API int  dw8_nav_global_configure_from_env(void);
DW8_NAV_API int  dw8_nav_global_is_active(void);
DW8_NAV_API void dw8_nav_global_on_tick(uint32_t frame);
DW8_NAV_API void dw8_nav_global_get_status(dw8_nav_status_t *out_status);
DW8_NAV_API int  dw8_nav_global_finalize(void);
DW8_NAV_API void dw8_nav_global_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_NAV_BOT_H */
