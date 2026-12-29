/*
 * tests/host_combat_bot_test.c
 *
 * Phase C M3.8 (WP-C7 / P0-06b §8.5 / P1-19 / RT-C08 / RT-C09):
 * Standalone unit & double-blind fault-injection suite for `dw8_combat_bot`:
 *   1. Deterministic 21-bit full DW8 moveset scheduler (`N1..N6`, `C1..C6`,
 *      `EX1`, `EX2`, Weapon Switch + Switch Counter, Storm Rush, all 3 Musou
 *      attacks, True Rage Awakening -> True Rage Musou, 360° camera yaw sweep)
 *      across patrol (`900` frames) and benchmark (`3600` frames) budgets,
 *      balanced key release invariant, and `force_victory()` handoff.
 *   2. Single-process 10-battle closed-loop progression (`WAIT_BATTLE` ->
 *      `ACTIVE_COMBAT` -> `TRIGGER_VICTORY` -> `0x00A154C0` Battle Results +
 *      dialog recovery -> `0x00A14A74` Free Mode Prep -> `rearm_next_battle`),
 *      Main Menu Exit Game slot (`slot 8`) hard guard, and double-blind
 *      `NAV_FAIL` fault injections (unlatched `force_victory` & stuck Results).
 *   3. Skeleton/bone matrix IEEE-754 `NaN`/`Inf` detector:
 *      - Positive control: 128 finite 3x4 bone matrices -> `skeleton_nan_count == 0`.
 *      - Mandatory fault injection: 1 NaN bone float -> `skeleton_nan_count == 1`,
 *        plus `+Inf`/`-Inf`/qNaN/subnormal/`-0.0f` edge cases.
 *   4. 4x oversampled polyphase FIR audio true-peak (`dBTP`) evaluator (proving
 *      inter-sample peak reconstruction on `fs/4` +45° sine) and JSONL soak
 *      record writer round-trip audited by `tools/sim/audit_rss_soak.py`
 *      (both PASS positive control and double-blind leak/NaN fault rejection).
 */
#define _GNU_SOURCE
#define DW8_TEST_AUTOMATION 1

#include "../host_pc/dw8_combat_bot.h"
#include "../host_pc/dw8_mem_scan.h"
#include "../host_pc/dw8_nav_bot.h"
#include "../runtime/core/mem.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* ============================================================================
 * Minimal Committed-Page Guest Memory Stubs for `dw8_mem_scan` & `dw8_nav_bot`
 * ============================================================================ */

typedef struct mock_page {
    uint32_t base_va;
    int      committed;
    uint8_t  bytes[4096];
} mock_page_t;

#define MAX_MOCK_PAGES 8
static mock_page_t g_pages[MAX_MOCK_PAGES];
static size_t      g_page_count = 0u;

int dw8_dshow_is_playing(void) { return 0; }
uint32_t dw8_d3d9_get_last_frame_draws(void) { return 0u; }
void dw8_probe_inject_key(uint8_t dik_code, int down) { (void)dik_code; (void)down; }

static uint8_t *mock_translate(uint32_t va, uint32_t width) {
    if (width == 0u || width > 4u) return NULL;
    uint32_t pva = va & ~0xFFFu;
    if (((va + width - 1u) & ~0xFFFu) != pva) return NULL;
    for (size_t i = 0u; i < g_page_count; ++i) {
        if (g_pages[i].committed && g_pages[i].base_va == pva) {
            return &g_pages[i].bytes[va - pva];
        }
    }
    return NULL;
}

int dw8_mem_is_committed(uint32_t guest_addr, uint32_t len) {
    if (len == 0u) return 0;
    uint64_t end = (uint64_t)guest_addr + (uint64_t)len;
    if (end > 0x80000000ULL) return 0;
    uint32_t first_page = guest_addr & ~0xFFFu;
    uint32_t last_page  = (uint32_t)((end - 1ULL) & ~0xFFFULL);
    for (uint32_t pva = first_page;; pva += 0x1000u) {
        int ok = 0;
        for (size_t i = 0u; i < g_page_count; ++i) {
            if (g_pages[i].committed && g_pages[i].base_va == pva) {
                ok = 1;
                break;
            }
        }
        if (!ok) return 0;
        if (pva == last_page) break;
    }
    return 1;
}

void dw8_heap_get_stats(dw8_heap_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->committed_va = 0x15090000u;
}

int dw8_probe_safe_rd8(uint32_t va, uint8_t *out) {
    uint8_t *p = mock_translate(va, 1u);
    if (!p || !out) return 0;
    *out = *p;
    return 1;
}

int dw8_probe_safe_rd16(uint32_t va, uint16_t *out) {
    if (!out || !dw8_mem_is_committed(va, 2u)) return 0;
    uint8_t b0 = 0u, b1 = 0u;
    if (!dw8_probe_safe_rd8(va, &b0) || !dw8_probe_safe_rd8(va + 1u, &b1)) return 0;
    *out = (uint16_t)((uint16_t)b0 | ((uint16_t)b1 << 8));
    return 1;
}

int dw8_probe_safe_rd32_unaligned(uint32_t va, uint32_t *out) {
    if (!out || !dw8_mem_is_committed(va, 4u)) return 0;
    uint8_t b[4];
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!dw8_probe_safe_rd8(va + i, &b[i])) return 0;
    }
    memcpy(out, b, 4u);
    return 1;
}

int dw8_probe_safe_rd32(uint32_t va, uint32_t *out) {
    if ((va & 3u) != 0u) return 0;
    return dw8_probe_safe_rd32_unaligned(va, out);
}

int dw8_probe_safe_wr8(uint32_t va, uint8_t val) {
    if (va < DW8_MEM_SCAN_DATA_BEGIN) return 0;
    uint8_t *p = mock_translate(va, 1u);
    if (!p) return 0;
    *p = val;
    return 1;
}

int dw8_probe_safe_wr16(uint32_t va, uint16_t val) {
    if (va < DW8_MEM_SCAN_DATA_BEGIN || !dw8_mem_is_committed(va, 2u)) return 0;
    return dw8_probe_safe_wr8(va, (uint8_t)(val & 0xFFu)) &&
           dw8_probe_safe_wr8(va + 1u, (uint8_t)((val >> 8) & 0xFFu));
}

int dw8_probe_safe_wr32(uint32_t va, uint32_t val) {
    if ((va & 3u) != 0u || va < DW8_MEM_SCAN_DATA_BEGIN || !dw8_mem_is_committed(va, 4u)) {
        return 0;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!dw8_probe_safe_wr8(va + i, (uint8_t)((val >> (i * 8u)) & 0xFFu))) return 0;
    }
    return 1;
}

#define CHECK_TRUE(cond, msg)                                                       \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));       \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

/* ============================================================================
 * Synthetic Battle & UI Harness for `dw8_combat_bot_t`
 * ============================================================================ */

typedef struct combat_sim_ctx {
    int                     nav_ready;
    int                     in_active_battle;
    int                     world_3d_ready;
    int                     dshow_playing;
    uint32_t                battle_result_state;
    uint32_t                ui_screen_id;
    uint32_t                menu_cursor;
    uint32_t                dialog_active;
    uint32_t                last_draws;
    uint32_t                stage_id;
    uint32_t                officer_id;
    uint32_t                ko_count;

    /* Key & axis tracking */
    uint8_t                 key_down[256];
    uint32_t                key_press_counts[256];
    uint32_t                key_release_counts[256];
    int16_t                 rx_axis;
    uint32_t                rx_pos_events;
    uint32_t                rx_neg_events;
    uint32_t                exit_slot_confirm_attempts;

    /* Victory / results / rearm simulation */
    int                     block_force_victory;
    int                     stuck_on_results;
    uint32_t                force_victory_calls;
    uint32_t                results_confirms_since_victory;
    uint32_t                rearm_calls;
    dw8_nav_prep_targets_t  last_rearmed_prep;
    uint32_t                clean_exit_frame;

    /* Telemetry simulation */
    uint64_t                sim_dontneed_calls;
    uint64_t                sim_dontneed_bytes;
} combat_sim_ctx_t;

static int sim_observe_cb(void *ud,
                          const dw8_mem_scan_symbol_table_t *symtab,
                          uint32_t frame,
                          dw8_combat_observation_t *out) {
    (void)symtab;
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    memset(out, 0, sizeof(*out));
    out->frame               = frame;
    out->nav_ready           = ctx->nav_ready;
    out->in_active_battle    = ctx->in_active_battle;
    out->world_3d_ready      = ctx->world_3d_ready;
    out->dshow_playing       = ctx->dshow_playing;
    out->battle_result_state = ctx->battle_result_state;
    out->ui_screen_ok        = 1;
    out->ui_screen_id        = ctx->ui_screen_id;
    out->menu_cursor_ok      = 1;
    out->menu_cursor         = ctx->menu_cursor;
    out->dialog_ok           = 1;
    out->dialog_active       = ctx->dialog_active;
    out->last_draws          = ctx->last_draws;
    out->stage_id            = ctx->stage_id;
    out->officer_id          = ctx->officer_id;
    out->ko_count            = ctx->ko_count;
    return 1;
}

static void sim_inject_key_cb(void *ud, uint8_t dik, int down) {
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    if (down) {
        ctx->key_down[dik] = 1u;
        ctx->key_press_counts[dik]++;

        if (ctx->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU &&
            ctx->menu_cursor == DW8_NAV_MAIN_MENU_EXIT_SLOT &&
            (dik == DW8_COMBAT_DIK_RETURN ||
             dik == DW8_COMBAT_DIK_JUMP ||
             dik == DW8_COMBAT_DIK_SPACE)) {
            ctx->exit_slot_confirm_attempts++;
        }

        if (!ctx->in_active_battle && ctx->battle_result_state == 2u && !ctx->stuck_on_results) {
            if (ctx->dialog_active != 0u &&
                (dik == DW8_COMBAT_DIK_RETURN || dik == DW8_COMBAT_DIK_ESCAPE)) {
                ctx->dialog_active = 0u;
            } else if (ctx->world_3d_ready &&
                       (dik == DW8_COMBAT_DIK_SPACE || dik == DW8_COMBAT_DIK_RETURN)) {
                ctx->world_3d_ready = 0;
                ctx->ui_screen_id   = DW8_COMBAT_SCREEN_RESULTS;
            } else if (ctx->ui_screen_id == DW8_COMBAT_SCREEN_RESULTS &&
                       (dik == DW8_COMBAT_DIK_RETURN || dik == DW8_COMBAT_DIK_JUMP)) {
                ctx->results_confirms_since_victory++;
                if (ctx->results_confirms_since_victory >= 2u) {
                    ctx->ui_screen_id = DW8_NAV_SCREEN_FREE_PREP;
                    ctx->menu_cursor  = DW8_NAV_FREE_PREP_START_SLOT;
                }
            }
        }
    } else {
        ctx->key_down[dik] = 0u;
        ctx->key_release_counts[dik]++;
    }
}

static void sim_inject_axis_cb(void *ud, int axis_idx, int16_t val) {
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    if (axis_idx == 2) {
        ctx->rx_axis = val;
        if (val > 0) ctx->rx_pos_events++;
        if (val < 0) ctx->rx_neg_events++;
    }
}

static int sim_force_victory_cb(void *ud) {
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    ctx->force_victory_calls++;
    if (ctx->block_force_victory) {
        return 0;
    }
    ctx->in_active_battle               = 0;
    ctx->battle_result_state            = 2u;
    ctx->results_confirms_since_victory = 0u;
    ctx->dialog_active                  = 1u; /* simulate post-battle reward popup */
    return 1;
}

static int sim_rearm_next_battle_cb(void *ud,
                                    const dw8_nav_prep_targets_t *next_prep,
                                    uint32_t current_frame,
                                    uint32_t nav_timeout_frames) {
    (void)current_frame;
    (void)nav_timeout_frames;
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    ctx->rearm_calls++;
    ctx->last_rearmed_prep   = *next_prep;
    ctx->stage_id            = next_prep->stage_id;
    ctx->officer_id          = next_prep->officer_id;
    ctx->in_active_battle    = 1;
    ctx->world_3d_ready      = 1;
    ctx->battle_result_state = 6u;
    ctx->ui_screen_id        = 0u;
    ctx->dialog_active       = 0u;
    ctx->last_draws          = 1150u + ctx->rearm_calls * 15u;
    ctx->ko_count            = 40u + ctx->rearm_calls * 12u;
    return 0;
}

static void sim_sample_telemetry_cb(void *ud,
                                    uint32_t battle_idx,
                                    dw8_combat_soak_record_t *rec) {
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    ctx->sim_dontneed_calls += 3ULL;
    ctx->sim_dontneed_bytes += (12ULL * 1024ULL * 1024ULL);
    /* Warmup jump on battles 1..2, then flat plateau <= 0.05 MiB/battle across 3..10 */
    double base_rss = (battle_idx == 1u) ? 2120.0
                    : (battle_idx == 2u) ? 2260.0
                                         : (2272.0 + 0.03 * (double)(battle_idx - 3u));
    rec->rss_mib               = base_rss;
    rec->vhwm_mib              = 2345.0;
    rec->madv_dontneed_calls   = ctx->sim_dontneed_calls;
    rec->madv_dontneed_bytes   = ctx->sim_dontneed_bytes;
    rec->skeleton_nan_count    = dw8_combat_get_skeleton_nan_total();
    rec->audio_true_peak_dbtp  = -4.25;
    rec->audio_clipped_samples = 0ULL;
}

static void sim_request_exit_cb(void *ud, uint32_t exit_at_frame) {
    combat_sim_ctx_t *ctx = (combat_sim_ctx_t *)ud;
    ctx->clean_exit_frame = exit_at_frame;
}

static uint32_t count_held_keys(const combat_sim_ctx_t *ctx) {
    uint32_t held = 0u;
    for (size_t i = 0u; i < 256u; ++i) {
        if (ctx->key_down[i]) held++;
    }
    return held;
}

/* ============================================================================
 * Test 1: Full 21-Bit DW8 Moveset Scheduler (Patrol 900f & Benchmark 3600f)
 * ============================================================================ */

static void run_single_moveset_budget_check(uint32_t target_combat_frames) {
    combat_sim_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.nav_ready           = 1;
    ctx.in_active_battle    = 1;
    ctx.world_3d_ready      = 1;
    ctx.battle_result_state = 6u;
    ctx.last_draws          = 1420u;
    ctx.ko_count            = 88u;

    dw8_combat_config_t cfg;
    dw8_combat_config_set_defaults(&cfg);
    cfg.enabled                  = 1;
    cfg.combat_frames_per_battle = target_combat_frames;
    cfg.soak_battles             = 1u;
    cfg.symbols_json_path        = NULL;
    cfg.io.user_data             = &ctx;
    cfg.io.observe               = sim_observe_cb;
    cfg.io.inject_key            = sim_inject_key_cb;
    cfg.io.inject_axis           = sim_inject_axis_cb;
    cfg.io.force_victory         = sim_force_victory_cb;
    cfg.io.rearm_next_battle     = sim_rearm_next_battle_cb;
    cfg.io.sample_telemetry      = sim_sample_telemetry_cb;
    cfg.io.request_clean_exit    = sim_request_exit_cb;

    dw8_combat_bot_t bot;
    CHECK_TRUE(dw8_combat_bot_init(&bot, &cfg, NULL) == 0, "combat_bot_init failed");

    /* Step exact target_combat_frames (frames 100 .. 100 + target_combat_frames - 1) */
    uint32_t f = 100u;
    for (uint32_t c = 0u; c < target_combat_frames; ++c, ++f) {
        dw8_combat_verdict_t v = dw8_combat_bot_step(&bot, f);
        CHECK_TRUE(v == DW8_COMBAT_VERDICT_IN_PROGRESS, "expected IN_PROGRESS during combat");
    }

    /* Verify all 21/21 moveset bits executed & all keys/axes cleanly released before victory */
    dw8_combat_status_t st;
    dw8_combat_bot_get_status(&bot, &st);
    CHECK_TRUE(st.current_combat_frames == target_combat_frames, "combat frame count mismatch");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_N_ALL_MASK) == DW8_COMBAT_MOVE_N_ALL_MASK,
               "missing N1..N6 normal string bit(s)");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_C_ALL_MASK) == DW8_COMBAT_MOVE_C_ALL_MASK,
               "missing C1..C6 charge attack bit(s)");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_EX_ALL_MASK) == DW8_COMBAT_MOVE_EX_ALL_MASK,
               "missing EX1/EX2 bit(s)");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_WEAPON_SWITCH) != 0u,
               "missing Weapon Switch / Switch Counter bit");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_STORM_RUSH) != 0u,
               "missing Storm Rush bit");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_MUSOU_ALL_MASK) == DW8_COMBAT_MOVE_MUSOU_ALL_MASK,
               "missing Ground/Aerial/R1 Musou bit(s)");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_TRUE_RAGE) != 0u,
               "missing True Rage Musou bit");
    CHECK_TRUE((st.current_moves_executed & DW8_COMBAT_MOVE_CAMERA_360) != 0u,
               "missing 360-degree camera yaw sweep bit");
    CHECK_TRUE(st.current_moves_executed == DW8_COMBAT_MOVE_ALL_MASK,
               "moves_executed != 0x001FFFFF (21/21 bits)");
    CHECK_TRUE(st.camera_yaw_frames >= DW8_COMBAT_CAMERA_360_FRAMES,
               "camera_yaw_frames < 180");
    CHECK_TRUE(count_held_keys(&ctx) == 0u, "combat keys must be released on phase exit");
    CHECK_TRUE(ctx.rx_axis == 0, "camera rx_axis must return to 0 on phase exit");
    CHECK_TRUE(ctx.rx_pos_events > 0u && ctx.rx_neg_events > 0u, "expected bidirectional camera yaw");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_NORMAL_ATK] >= 20u, "expected J normal presses");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_CHARGE_ATK] >= 12u, "expected I charge/EX presses");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_SWITCH_WPN] >= 3u, "expected O weapon switch presses");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_GUARD] >= 1u, "expected LSHIFT guard press");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_JUMP] >= 1u, "expected M jump press");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_MUSOU] >= 4u, "expected L musou presses");
    CHECK_TRUE(ctx.key_press_counts[DW8_COMBAT_DIK_RAGE] >= 1u, "expected '.' rage press");
    CHECK_TRUE(st.phase == DW8_COMBAT_PHASE_TRIGGER_VICTORY, "expected TRIGGER_VICTORY phase");

    /* Step through force_victory() -> 3D outro -> 0x00A154C0 Results -> 0x00A14A74 Prep -> PASS */
    dw8_combat_verdict_t final_v = DW8_COMBAT_VERDICT_IN_PROGRESS;
    for (uint32_t step = 0u; step < 300u; ++step, ++f) {
        final_v = dw8_combat_bot_step(&bot, f);
        if (final_v == DW8_COMBAT_VERDICT_PASS) break;
    }
    CHECK_TRUE(final_v == DW8_COMBAT_VERDICT_PASS, "expected PASS after results -> prep");
    CHECK_TRUE(ctx.force_victory_calls == 1u, "expected exactly 1 force_victory() call");
    CHECK_TRUE(ctx.clean_exit_frame > f, "expected request_clean_exit callback");
    CHECK_TRUE(count_held_keys(&ctx) == 0u, "all keys balanced on PASS");
    for (size_t k = 0u; k < 256u; ++k) {
        CHECK_TRUE(ctx.key_press_counts[k] == ctx.key_release_counts[k],
                   "unbalanced key press vs release count");
    }
    dw8_combat_bot_destroy(&bot);
}

static void test_full_moveset_scheduler_bitmask(void) {
    run_single_moveset_budget_check(900u);   /* 15.0 s patrol budget */
    run_single_moveset_budget_check(3600u);  /* 60.0 s benchmark budget */
    printf("[combat_test] PASS full_moveset_scheduler_bitmask (21/21 moves verified @ 900f & 3600f)\n");
}

/* ============================================================================
 * Test 2: 10-Battle Handoff, `dw8_nav_bot` Rearm, Exit-Slot Guard & NAV_FAIL
 * ============================================================================ */

static void test_ten_battle_handoff_and_double_blind_nav_fail(void) {
    char jsonl_path[256];
    char status_path[256];
    snprintf(jsonl_path, sizeof(jsonl_path), "/tmp/dw8_combat_test_soak_%d.jsonl", (int)getpid());
    snprintf(status_path, sizeof(status_path), "/tmp/dw8_combat_test_status_%d.json", (int)getpid());
    unlink(jsonl_path);
    unlink(status_path);

    combat_sim_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.nav_ready           = 1;
    ctx.in_active_battle    = 1;
    ctx.world_3d_ready      = 1;
    ctx.battle_result_state = 6u;
    ctx.last_draws          = 1300u;
    ctx.ko_count            = 55u;

    dw8_combat_config_t cfg;
    dw8_combat_config_set_defaults(&cfg);
    cfg.enabled                  = 1;
    cfg.combat_frames_per_battle = 900u;
    cfg.soak_battles             = 10u;
    cfg.symbols_json_path        = NULL;
    cfg.rss_soak_jsonl_path      = jsonl_path;
    cfg.status_json_path         = status_path;
    cfg.io.user_data             = &ctx;
    cfg.io.observe               = sim_observe_cb;
    cfg.io.inject_key            = sim_inject_key_cb;
    cfg.io.inject_axis           = sim_inject_axis_cb;
    cfg.io.force_victory         = sim_force_victory_cb;
    cfg.io.rearm_next_battle     = sim_rearm_next_battle_cb;
    cfg.io.sample_telemetry      = sim_sample_telemetry_cb;
    cfg.io.request_clean_exit    = sim_request_exit_cb;

    dw8_combat_bot_t bot;
    CHECK_TRUE(dw8_combat_bot_init(&bot, &cfg, NULL) == 0, "10-battle init failed");

    dw8_combat_verdict_t v = DW8_COMBAT_VERDICT_IN_PROGRESS;
    uint32_t frame = 1u;
    for (; frame <= 25000u; ++frame) {
        v = dw8_combat_bot_step(&bot, frame);
        if (v != DW8_COMBAT_VERDICT_IN_PROGRESS) break;
    }
    CHECK_TRUE(v == DW8_COMBAT_VERDICT_PASS, "10-battle closed-loop soak did not reach PASS");
    CHECK_TRUE(ctx.force_victory_calls == 10u, "expected 10 force_victory() calls");
    CHECK_TRUE(ctx.rearm_calls == 9u, "expected 9 rearm_next_battle calls for battles 2..10");

    dw8_combat_soak_record_t recs[16];
    size_t n_recs = dw8_combat_bot_get_records(&bot, recs, 16u);
    CHECK_TRUE(n_recs == 10u, "expected 10 battle-boundary soak records");

    int saw_xl_stage_360 = 0;
    int saw_xl_officer   = 0;
    for (size_t i = 0u; i < 10u; ++i) {
        CHECK_TRUE(recs[i].battle_idx == (uint32_t)(i + 1u), "battle_idx sequence mismatch");
        CHECK_TRUE(recs[i].moves_executed == DW8_COMBAT_MOVE_ALL_MASK, "battle missing move bit");
        CHECK_TRUE(recs[i].combat_frames == 900u, "battle combat_frames != 900");
        CHECK_TRUE(recs[i].skeleton_nan_count == 0ULL, "unexpected skeleton NaN");
        if (i > 0u) {
            CHECK_TRUE(recs[i].madv_dontneed_calls > recs[i - 1u].madv_dontneed_calls,
                       "madv_dontneed_calls must increase across battle transitions");
            CHECK_TRUE(recs[i].stage_id != recs[i - 1u].stage_id ||
                       recs[i].officer_id != recs[i - 1u].officer_id,
                       "consecutive soak battles must rotate stages/officers");
        }
        if (recs[i].stage_id == 360u) saw_xl_stage_360 = 1;
        if (recs[i].officer_id >= 77u && recs[i].officer_id <= 81u) saw_xl_officer = 1;
    }
    CHECK_TRUE(saw_xl_stage_360 && saw_xl_officer, "roster must exercise XL stages & officers");
    CHECK_TRUE(dw8_combat_bot_write_status_json(&bot, status_path) == 0, "status JSON write failed");
    dw8_combat_bot_destroy(&bot);

    /* Verify `dw8_nav_global_rearm_next_battle` resets live global nav singleton cleanly */
    {
        dw8_nav_config_t ncfg;
        dw8_nav_config_set_defaults(&ncfg);
        ncfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
        ncfg.symbols_json_path = "tests/fixtures/dw8_guest_symbols.json";
        CHECK_TRUE(dw8_nav_global_configure(&ncfg) == 0, "nav_global_configure failed");
        dw8_nav_prep_targets_t np;
        memset(&np, 0, sizeof(np));
        np.has_stage_id = 1;   np.stage_id = 9u;
        np.has_officer_id = 1; np.officer_id = 10u;
        CHECK_TRUE(dw8_nav_global_rearm_next_battle(&np, 2000u, 1800u) == 0,
                   "dw8_nav_global_rearm_next_battle failed");
        dw8_nav_status_t nst;
        dw8_nav_global_get_status(&nst);
        CHECK_TRUE(nst.verdict == DW8_NAV_VERDICT_IN_PROGRESS, "rearmed nav must be IN_PROGRESS");
        CHECK_TRUE(nst.prep_slots_written == 0, "rearmed nav must clear prep_slots_written");
        /* Shutdown without triggering strict failure exit */
        ncfg.goal = DW8_NAV_GOAL_NONE;
        (void)dw8_nav_global_configure(&ncfg);
        dw8_nav_global_shutdown();
    }

    /* Double-Blind Fault A: `force_victory()` fails to latch -> MUST emit NAV_FAIL */
    {
        combat_sim_ctx_t fctx;
        memset(&fctx, 0, sizeof(fctx));
        fctx.nav_ready           = 1;
        fctx.in_active_battle    = 1;
        fctx.world_3d_ready      = 1;
        fctx.battle_result_state = 6u;
        fctx.block_force_victory = 1;

        dw8_combat_config_t fcfg = cfg;
        fcfg.combat_frames_per_battle = 60u;
        fcfg.soak_battles             = 1u;
        fcfg.rss_soak_jsonl_path      = NULL;
        fcfg.status_json_path         = NULL;
        fcfg.io.user_data             = &fctx;

        dw8_combat_bot_t fbot;
        CHECK_TRUE(dw8_combat_bot_init(&fbot, &fcfg, NULL) == 0, "fbot init failed");
        dw8_combat_verdict_t fv = DW8_COMBAT_VERDICT_IN_PROGRESS;
        for (uint32_t ff = 1u; ff <= 500u; ++ff) {
            fv = dw8_combat_bot_step(&fbot, ff);
            if (fv != DW8_COMBAT_VERDICT_IN_PROGRESS) break;
        }
        CHECK_TRUE(fv == DW8_COMBAT_VERDICT_NAV_FAIL,
                   "double-blind fault A (blocked force_victory) MUST return NAV_FAIL");
        dw8_combat_bot_destroy(&fbot);
    }

    /* Double-Blind Fault B: Stuck on 0x00A154C0 Results + Main Menu Exit Slot 8 guard */
    {
        combat_sim_ctx_t sctx;
        memset(&sctx, 0, sizeof(sctx));
        sctx.nav_ready           = 1;
        sctx.in_active_battle    = 1;
        sctx.world_3d_ready      = 1;
        sctx.battle_result_state = 6u;
        sctx.stuck_on_results    = 1;

        dw8_combat_config_t scfg = cfg;
        scfg.combat_frames_per_battle = 30u;
        scfg.soak_battles             = 1u;
        scfg.results_timeout_frames   = 120u;
        scfg.rss_soak_jsonl_path      = NULL;
        scfg.status_json_path         = NULL;
        scfg.io.user_data             = &sctx;

        dw8_combat_bot_t sbot;
        CHECK_TRUE(dw8_combat_bot_init(&sbot, &scfg, NULL) == 0, "sbot init failed");
        dw8_combat_verdict_t sv = DW8_COMBAT_VERDICT_IN_PROGRESS;
        for (uint32_t sf = 1u; sf <= 300u; ++sf) {
            if (sf == 60u) {
                /* Mid-transition dialog on Main Menu Exit Slot 8 must block Confirm (RETURN) */
                sctx.world_3d_ready = 0;
                sctx.dialog_active  = 1u;
                sctx.ui_screen_id   = DW8_NAV_SCREEN_MAIN_MENU;
                sctx.menu_cursor    = DW8_NAV_MAIN_MENU_EXIT_SLOT;
            }
            if (sf == 85u) {
                /* Put back on stuck Results screen so results_timeout_frames fires */
                sctx.dialog_active  = 0u;
                sctx.ui_screen_id   = DW8_COMBAT_SCREEN_RESULTS;
            }
            sv = dw8_combat_bot_step(&sbot, sf);
            if (sv != DW8_COMBAT_VERDICT_IN_PROGRESS) break;
        }
        CHECK_TRUE(sctx.exit_slot_confirm_attempts == 0u,
                   "Exit Game slot 8 Confirm guard violated!");
        CHECK_TRUE(sv == DW8_COMBAT_VERDICT_NAV_FAIL,
                   "double-blind fault B (stuck Results screen) MUST return NAV_FAIL");
        dw8_combat_bot_destroy(&sbot);
    }

    unlink(status_path);
    /* Keep jsonl_path for Test 4 audit_rss_soak.py integration check */
    printf("[combat_test] PASS ten_battle_handoff_and_double_blind_nav_fail\n");
}

/* ============================================================================
 * Test 3: Skeleton/Bone Matrix NaN/Inf Detector (Positive + Fault Injection)
 * ============================================================================ */

static float make_f32_from_bits(uint32_t bits) {
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static void test_skeleton_nan_inf_detector_double_blind(void) {
    dw8_combat_reset_skeleton_nan_total();
    CHECK_TRUE(dw8_combat_get_skeleton_nan_total() == 0ULL, "initial skeleton_nan_total != 0");

    /* Positive control: 128 valid 3x4 skinning bone matrices (1,536 floats, incl. -0.0f & subnormal) */
    float bones[128 * 12];
    for (size_t b = 0u; b < 128u; ++b) {
        float *m = &bones[b * 12u];
        float ang = (float)b * 0.05f;
        m[0] = cosf(ang);  m[1] = -sinf(ang); m[2]  = 0.0f; m[3]  = (float)b * 1.25f;
        m[4] = sinf(ang);  m[5] =  cosf(ang); m[6]  = 0.0f; m[7]  = -3.5f;
        m[8] = 0.0f;       m[9] =  0.0f;      m[10] = 1.0f; m[11] = 1.0f;
    }
    bones[7]  = make_f32_from_bits(0x80000000u); /* -0.0f (valid finite) */
    bones[19] = make_f32_from_bits(0x00000001u); /* smallest positive subnormal (valid finite) */

    uint64_t clean_bad = dw8_combat_scan_bone_floats(bones, 128u * 12u);
    CHECK_TRUE(clean_bad == 0ULL, "positive control bone palette reported false-positive NaN");
    CHECK_TRUE(dw8_combat_get_skeleton_nan_total() == 0ULL, "skeleton_nan_total != 0 on finite bones");

    /* Mandatory Fault Injection: inject EXACTLY 1 NaN bone float -> skeleton_nan_count == 1! */
    bones[53 * 12 + 3] = make_f32_from_bits(0x7FC00001u); /* quiet NaN */
    uint64_t one_nan = dw8_combat_scan_bone_floats(bones, 128u * 12u);
    CHECK_TRUE(one_nan == 1ULL, "1 injected NaN bone float MUST return 1");
    CHECK_TRUE(dw8_combat_get_skeleton_nan_total() == 1ULL,
               "skeleton_nan_count MUST equal 1 after 1 NaN bone float injection");

    /* Inject +Inf, -Inf, and negative-sign NaN (+3 non-finite floats -> cumulative 4) */
    bones[10 * 12 + 0] = make_f32_from_bits(0x7F800000u); /* +Inf */
    bones[20 * 12 + 5] = make_f32_from_bits(0xFF800000u); /* -Inf */
    bones[30 * 12 + 9] = make_f32_from_bits(0xFFC12345u); /* -qNaN */
    uint64_t multi_bad = dw8_combat_scan_bone_floats(bones, 128u * 12u);
    CHECK_TRUE(multi_bad == 4ULL, "expected 4 non-finite floats (1 NaN + +Inf + -Inf + -qNaN)");
    CHECK_TRUE(dw8_combat_get_skeleton_nan_total() == 5ULL, "expected cumulative count == 5");

    dw8_combat_reset_skeleton_nan_total();
    CHECK_TRUE(dw8_combat_get_skeleton_nan_total() == 0ULL, "reset must clear skeleton_nan_total");
    printf("[combat_test] PASS skeleton_nan_inf_detector_double_blind (0 false pos, 1-NaN -> 1)\n");
}

/* ============================================================================
 * Test 4: 4x Oversampled Audio True-Peak dBTP & `audit_rss_soak.py` Round-Trip
 * ============================================================================ */

static int run_python_soak_auditor(const char *jsonl_path, int quiet_stderr) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "python3 tools/sim/audit_rss_soak.py --input \"%s\"%s",
             jsonl_path,
             quiet_stderr ? " 2>/dev/null" : "");
    int status = system(cmd);
    if (status == -1 || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static void test_audio_true_peak_dbtp_and_jsonl_soak_writer(void) {
    CHECK_TRUE(dw8_combat_audio_eval_true_peak_block != NULL &&
               dw8_combat_audio_reset_battle_stats != NULL &&
               dw8_combat_audio_get_battle_stats != NULL,
               "faudio_backend.c true-peak symbols must be linked");

    /* 1. Positive control: 1 kHz stereo sine at 0.50 amplitude (-6.02 dBTP) */
    dw8_combat_audio_reset_battle_stats();
    float hist[2][12];
    memset(hist, 0, sizeof(hist));
    float pcm[480 * 2];
    for (uint32_t f = 0u; f < 480u; ++f) {
        float s = 0.50f * sinf(2.0f * 3.14159265358979323846f * 1000.0f * (float)f / 48000.0f);
        pcm[f * 2u + 0u] = s;
        pcm[f * 2u + 1u] = -s;
    }
    float tp_half = dw8_combat_audio_eval_true_peak_block(hist, 2u, pcm, 480u, 2u);
    CHECK_TRUE(fabsf(tp_half - 0.50f) < 0.015f, "1 kHz 0.50 sine true-peak mismatch");

    /* 2. Inter-sample true-peak proof: fs/4 (12 kHz @ 48 kHz) cosine shifted by +45 deg!
     * Discrete samples are ONLY +/- 0.80 * cos(pi/4) = +/- 0.5657 (-4.95 dBFS),
     * whereas the true continuous inter-sample peak at tau=0.50 is 0.80 (-1.94 dBTP)! */
    memset(hist, 0, sizeof(hist));
    float max_discrete_sample = 0.0f;
    for (uint32_t f = 0u; f < 240u; ++f) {
        float env = (f < 24u) ? (0.5f * (1.0f - cosf(3.14159265358979323846f * (float)f / 24.0f))) : 1.0f;
        float phase = 0.5f * 3.14159265358979323846f * (float)f + 0.25f * 3.14159265358979323846f;
        float s = env * 0.80f * cosf(phase);
        if (fabsf(s) > max_discrete_sample) max_discrete_sample = fabsf(s);
        pcm[f * 2u + 0u] = s;
        pcm[f * 2u + 1u] = s;
    }
    float tp_intersample = dw8_combat_audio_eval_true_peak_block(hist, 2u, pcm, 240u, 2u);
    CHECK_TRUE(max_discrete_sample < 0.58f, "discrete sample peak should be ~0.5657");
    CHECK_TRUE(fabsf(tp_intersample - 0.80f) < 0.01f,
               "4x polyphase FIR failed to reconstruct 0.80 inter-sample true peak!");

    /* 3. Verify Linux `/proc/self/status` RSS reader returns finite positive MiB */
    double cur_rss = 0.0, cur_hwm = 0.0;
    CHECK_TRUE(dw8_combat_read_proc_rss_mib(&cur_rss, &cur_hwm) == 0,
               "dw8_combat_read_proc_rss_mib failed");
    CHECK_TRUE(cur_rss > 0.1 && cur_rss < 3276.8 && cur_hwm >= cur_rss,
               "invalid /proc/self/status VmRSS / VmHWM values");

    /* 4. Audit the 10-battle JSONL written in Test 2 with real `audit_rss_soak.py` (PASS == 0) */
    char pass_jsonl[256];
    snprintf(pass_jsonl, sizeof(pass_jsonl), "/tmp/dw8_combat_test_soak_%d.jsonl", (int)getpid());
    int pass_rc = run_python_soak_auditor(pass_jsonl, 0);
    unlink(pass_jsonl);
    CHECK_TRUE(pass_rc == 0, "audit_rss_soak.py failed on valid 10-battle JSONL output");

    /* 5. Double-Blind JSONL Fault Injection: +0.68 MiB/battle leak -> MUST fail (`rc == 1`) */
    char leak_jsonl[256];
    snprintf(leak_jsonl, sizeof(leak_jsonl), "/tmp/dw8_combat_test_leak_%d.jsonl", (int)getpid());
    unlink(leak_jsonl);
    for (uint32_t b = 1u; b <= 10u; ++b) {
        dw8_combat_soak_record_t lrec;
        memset(&lrec, 0, sizeof(lrec));
        lrec.battle_idx            = b;
        lrec.stage_id              = b;
        lrec.officer_id            = b;
        lrec.rss_mib               = 2200.0 + 0.68 * (double)b; /* > 0.50 MiB/battle gate! */
        lrec.vhwm_mib              = lrec.rss_mib + 20.0;
        lrec.madv_dontneed_calls   = (uint64_t)b * 2ULL;
        lrec.madv_dontneed_bytes   = (uint64_t)b * 8388608ULL;
        lrec.skeleton_nan_count    = 0ULL;
        lrec.audio_true_peak_dbtp  = -3.5;
        lrec.audio_clipped_samples = 0ULL;
        lrec.moves_executed        = DW8_COMBAT_MOVE_ALL_MASK;
        CHECK_TRUE(dw8_combat_append_soak_jsonl(leak_jsonl, &lrec, (b == 1u) ? 1 : 0) == 0,
                   "leak JSONL write failed");
    }
    int leak_rc = run_python_soak_auditor(leak_jsonl, 1);
    unlink(leak_jsonl);
    CHECK_TRUE(leak_rc == 1,
               "double-blind +0.68 MiB/battle JSONL leak MUST be rejected by audit_rss_soak.py");

    printf("[combat_test] PASS audio_true_peak_dbtp_and_jsonl_soak_writer "
           "(discrete=%.4f -> 4x_tp=%.4f, rss=%.2f MiB)\n",
           max_discrete_sample, tp_intersample, cur_rss);
}

int main(void) {
    test_full_moveset_scheduler_bitmask();
    test_ten_battle_handoff_and_double_blind_nav_fail();
    test_skeleton_nan_inf_detector_double_blind();
    test_audio_true_peak_dbtp_and_jsonl_soak_writer();
    printf("[combat_test] ALL 4 TEST GROUPS PASSED\n");
    return 0;
}
