/*
 * host_pc/dw8_nav_bot.c
 *
 * Phase C M3.6 (WP-C5 / ERR-C01 / ERR-C03 / D-20 / RT-C08 / RT-C09):
 * Closed-loop two-stage menu navigator & pre-battle preparation slot injector.
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds; active ONLY
 * when compiled with -DDW8_TEST_AUTOMATION=1. Every exported symbol uses
 * the mandatory `dw8_nav_` prefix.
 */
#define _GNU_SOURCE
#define DW8_NAV_BOT_IMPLEMENTATION 1

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include "dw8_nav_bot.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Runtime probes exported by dshow_shim.c, d3d9_shim.c, and dinput8_shim.c */
extern int      dw8_dshow_is_playing(void);
extern uint32_t dw8_d3d9_get_last_frame_draws(void);
extern int      dw8_probe_safe_rd32(uint32_t va, uint32_t *out);
extern void     dw8_probe_inject_key(uint8_t dik_code, int down);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern int dw8_combat_global_is_active(void);
#endif

#define DW8_NAV_WORLD_MGR_VA          0x00AAEEF4u
#define DW8_NAV_COL_MGR_OFF           0x08u
#define DW8_NAV_OFFICER_STRIDE        0xE8u
#define DW8_NAV_MAX_CANONICAL_OFFICER 82u
#define DW8_NAV_WPN_INV_STRIDE        0x34u
#define DW8_NAV_DEFAULT_SYMBOLS_PATH  "tests/fixtures/dw8_guest_symbols.json"
#define DW8_NAV_SCREEN_STORY_STAGE_SEL 0x00A151F8u

/* ============================================================================
 * 1. Goal & Verdict String Helpers
 * ============================================================================ */

const char *dw8_nav_goal_name(dw8_nav_goal_t goal) {
    switch (goal) {
        case DW8_NAV_GOAL_NONE:             return "NONE";
        case DW8_NAV_GOAL_MAIN_MENU:        return "MAIN_MENU";
        case DW8_NAV_GOAL_STORY_PREP:       return "STORY_PREP";
        case DW8_NAV_GOAL_STORY_BATTLE:     return "STORY_BATTLE";
        case DW8_NAV_GOAL_FREE_PREP:        return "FREE_PREP";
        case DW8_NAV_GOAL_FREE_BATTLE:      return "FREE_BATTLE";
        case DW8_NAV_GOAL_AMBITION_PREP:    return "AMBITION_PREP";
        case DW8_NAV_GOAL_AMBITION_BATTLE:  return "AMBITION_BATTLE";
        case DW8_NAV_GOAL_CHALLENGE_PREP:   return "CHALLENGE_PREP";
        case DW8_NAV_GOAL_CHALLENGE_BATTLE: return "CHALLENGE_BATTLE";
        case DW8_NAV_GOAL_GALLERY:          return "GALLERY";
        case DW8_NAV_GOAL_S6_TOUR:          return "S6_TOUR";
        default:                            return "UNKNOWN";
    }
}

int dw8_nav_parse_goal(const char *s, dw8_nav_goal_t *out_goal) {
    if (!s || !s[0] || !out_goal) return 0;
    if (strcasecmp(s, "none") == 0)             { *out_goal = DW8_NAV_GOAL_NONE; return 1; }
    if (strcasecmp(s, "main_menu") == 0)        { *out_goal = DW8_NAV_GOAL_MAIN_MENU; return 1; }
    if (strcasecmp(s, "story_prep") == 0)       { *out_goal = DW8_NAV_GOAL_STORY_PREP; return 1; }
    if (strcasecmp(s, "story_battle") == 0 ||
        strcasecmp(s, "story") == 0)            { *out_goal = DW8_NAV_GOAL_STORY_BATTLE; return 1; }
    if (strcasecmp(s, "free_prep") == 0)        { *out_goal = DW8_NAV_GOAL_FREE_PREP; return 1; }
    if (strcasecmp(s, "free_battle") == 0 ||
        strcasecmp(s, "free") == 0 ||
        strcasecmp(s, "2p_battle") == 0 ||
        strcasecmp(s, "2p") == 0)               { *out_goal = DW8_NAV_GOAL_FREE_BATTLE; return 1; }
    if (strcasecmp(s, "ambition_prep") == 0)    { *out_goal = DW8_NAV_GOAL_AMBITION_PREP; return 1; }
    if (strcasecmp(s, "ambition_battle") == 0 ||
        strcasecmp(s, "ambition") == 0)         { *out_goal = DW8_NAV_GOAL_AMBITION_BATTLE; return 1; }
    if (strcasecmp(s, "challenge_prep") == 0)   { *out_goal = DW8_NAV_GOAL_CHALLENGE_PREP; return 1; }
    if (strcasecmp(s, "challenge_battle") == 0 ||
        strcasecmp(s, "challenge") == 0)        { *out_goal = DW8_NAV_GOAL_CHALLENGE_BATTLE; return 1; }
    if (strcasecmp(s, "gallery") == 0)          { *out_goal = DW8_NAV_GOAL_GALLERY; return 1; }
    if (strcasecmp(s, "s6_tour") == 0 ||
        strcasecmp(s, "s6") == 0)               { *out_goal = DW8_NAV_GOAL_S6_TOUR; return 1; }
    return 0;
}

const char *dw8_nav_verdict_name(dw8_nav_verdict_t v) {
    switch (v) {
        case DW8_NAV_VERDICT_IDLE:        return "IDLE";
        case DW8_NAV_VERDICT_IN_PROGRESS: return "IN_PROGRESS";
        case DW8_NAV_VERDICT_PASS:        return "PASS";
        case DW8_NAV_VERDICT_NAV_FAIL:    return "NAV_FAIL";
        default:                          return "UNKNOWN";
    }
}

/* ============================================================================
 * 2. Default Live Guest Runtime I/O Callbacks
 * ============================================================================ */

static int read_named_sym(const dw8_mem_scan_symbol_table_t *symtab,
                          const char *name,
                          uint32_t *out_val) {
    const dw8_guest_symbol_t *s = dw8_mem_scan_symtab_find(symtab, name);
    if (!s) return 0;
    return dw8_mem_scan_read_symbol(s, out_val);
}

static int write_named_sym_verified(const dw8_mem_scan_symbol_table_t *symtab,
                                    const char *name,
                                    uint32_t val) {
    const dw8_guest_symbol_t *s = dw8_mem_scan_symtab_find(symtab, name);
    if (!s) return 0;
    uint32_t mask = (s->width == 1u) ? 0xFFu : ((s->width == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
    uint32_t masked = val & mask;
    if (!dw8_mem_scan_write_symbol(s, masked)) return 0;
    uint32_t rd = 0u;
    if (!dw8_mem_scan_read_symbol(s, &rd)) return 0;
    return ((rd & mask) == masked) ? 1 : 0;
}

static int write_va_u8_verified(uint32_t va, uint8_t val) {
    if (!dw8_mem_scan_safe_write(va, 1u, (uint32_t)val)) return 0;
    uint32_t rd = 0u;
    if (!dw8_mem_scan_safe_read(va, 1u, &rd)) return 0;
    return ((uint8_t)(rd & 0xFFu) == val) ? 1 : 0;
}

static int write_va_u16_verified(uint32_t va, uint16_t val) {
    if (!dw8_mem_scan_safe_write(va, 2u, (uint32_t)val)) return 0;
    uint32_t rd = 0u;
    if (!dw8_mem_scan_safe_read(va, 2u, &rd)) return 0;
    return ((uint16_t)(rd & 0xFFFFu) == val) ? 1 : 0;
}

static int default_live_observe(void *user_data,
                                const dw8_mem_scan_symbol_table_t *symtab,
                                uint32_t frame,
                                dw8_nav_observation_t *out_obs) {
    (void)user_data;
    if (!out_obs) return 0;
    memset(out_obs, 0, sizeof(*out_obs));
    out_obs->frame = frame;
    out_obs->dshow_playing = dw8_dshow_is_playing() ? 1 : 0;
    out_obs->last_draws = dw8_d3d9_get_last_frame_draws();

    uint32_t world_va = 0u, col_va = 0u;
    if (dw8_probe_safe_rd32(DW8_NAV_WORLD_MGR_VA, &world_va) && world_va != 0u) {
        if (dw8_probe_safe_rd32(world_va + DW8_NAV_COL_MGR_OFF, &col_va) && col_va != 0u) {
            out_obs->world_3d_ready = 1;
        }
    }
    if (dw8_probe_safe_rd32(0x00ABB7B0u, &out_obs->battle_result_state)) {
        out_obs->battle_state_ok = 1;
    }

    if (symtab && symtab->count > 0u) {
        out_obs->ui_screen_ok = read_named_sym(symtab, "ui_screen_id", &out_obs->ui_screen_id);
        out_obs->top_scene_ok = read_named_sym(symtab, "top_scene_id", &out_obs->top_scene_id);
        out_obs->dialog_ok = read_named_sym(symtab, "dialog_active", &out_obs->dialog_active);
        out_obs->game_mode_ok = read_named_sym(symtab, "game_mode", &out_obs->game_mode);

        if (out_obs->ui_screen_ok && out_obs->ui_screen_id == DW8_NAV_SCREEN_FREE_PREP) {
            out_obs->menu_cursor_ok = read_named_sym(symtab, "prep_menu_cursor", &out_obs->menu_cursor);
            if (!out_obs->menu_cursor_ok) {
                out_obs->menu_cursor_ok = read_named_sym(symtab, "menu_cursor", &out_obs->menu_cursor);
            }
            out_obs->substate_ok = read_named_sym(symtab, "prep_menu_substate", &out_obs->screen_substate);
        } else if (out_obs->ui_screen_ok && out_obs->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU) {
            out_obs->menu_cursor_ok = read_named_sym(symtab, "menu_cursor", &out_obs->menu_cursor);
            out_obs->substate_ok = read_named_sym(symtab, "main_menu_substate", &out_obs->screen_substate);
        } else if (out_obs->ui_screen_ok && out_obs->ui_screen_id == DW8_NAV_SCREEN_STORY_MENU) {
            uint32_t ui_mgr = 0u, ctrl = 0u, wptr = 0u;
            if (dw8_mem_scan_safe_read(0x00AC20BCu, 4u, &ui_mgr) && ui_mgr != 0u &&
                dw8_mem_scan_safe_read(ui_mgr + 0x755Cu, 4u, &ctrl) && ctrl != 0u) {
                out_obs->substate_ok    = dw8_mem_scan_safe_read(ctrl + 0x18u, 4u, &out_obs->screen_substate);
                out_obs->story_level_ok = dw8_mem_scan_safe_read(ctrl + 0x14u, 4u, &out_obs->story_level);
                if (dw8_mem_scan_safe_read(ctrl + 0x10u, 4u, &wptr) && wptr != 0u) {
                    out_obs->story_faction_ok = dw8_mem_scan_safe_read(wptr + 0x0Cu, 4u, &out_obs->story_faction_cursor);
                    out_obs->menu_cursor_ok   = dw8_mem_scan_safe_read(wptr + 0x14u, 4u, &out_obs->menu_cursor);
                }
            }
            if (!out_obs->menu_cursor_ok) {
                out_obs->menu_cursor_ok = read_named_sym(symtab, "menu_cursor", &out_obs->menu_cursor);
            }
        } else {
            out_obs->menu_cursor_ok = read_named_sym(symtab, "menu_cursor", &out_obs->menu_cursor);
        }
    }
    return 1;
}

static void default_live_inject_key(void *user_data, uint8_t dik_code, int down) {
    (void)user_data;
    dw8_probe_inject_key(dik_code, down);
}

static uint16_t resolve_owned_weapon_inv_slot(const dw8_mem_scan_symbol_table_t *symtab,
                                              uint32_t canonical_weapon_id) {
    uint32_t inv_base = 0u;
    if (read_named_sym(symtab, "weapon_inventory_ptr", &inv_base) && inv_base != 0u &&
        canonical_weapon_id < DW8_NAV_MAX_CANONICAL_OFFICER) {
        /* Base weapon categories 0..76 live at slots 0..228; XL 77..81 live at 1000..1012 */
        uint32_t cand_slots[2];
        size_t n_cands = 0u;
        if (canonical_weapon_id >= 77u) {
            cand_slots[n_cands++] = 1000u + (canonical_weapon_id - 77u) * 3u;
        }
        cand_slots[n_cands++] = canonical_weapon_id * 3u;
        for (size_t i = 0u; i < n_cands; ++i) {
            uint32_t flags = 0u;
            uint32_t slot_va = inv_base + cand_slots[i] * DW8_NAV_WPN_INV_STRIDE;
            if (dw8_mem_scan_safe_read(slot_va, 4u, &flags) && (flags & 1u) != 0u) {
                return (uint16_t)cand_slots[i];
            }
        }
    }
    return (uint16_t)(canonical_weapon_id & 0xFFFFu);
}

static int write_officer_weapon_slot(const dw8_mem_scan_symbol_table_t *symtab,
                                     uint32_t officer_id,
                                     int slot_idx,
                                     uint32_t canonical_weapon_id) {
    uint32_t off_tbl = 0u;
    if (read_named_sym(symtab, "officer_table_ptr", &off_tbl) && off_tbl != 0u &&
        officer_id < DW8_NAV_MAX_CANONICAL_OFFICER) {
        uint16_t inv_slot = resolve_owned_weapon_inv_slot(symtab, canonical_weapon_id);
        uint32_t rec_va = off_tbl + officer_id * DW8_NAV_OFFICER_STRIDE;
        uint32_t primary_off = (slot_idx == 0) ? 0x84u : 0x86u;
        uint32_t mirror_off  = (slot_idx == 0) ? 0xD0u : 0xD2u;
        if (!write_va_u16_verified(rec_va + primary_off, inv_slot)) return 0;
        (void)write_va_u16_verified(rec_va + mirror_off, inv_slot);
        return 1;
    }
    /* Fallback to direct symbol table entry (for synthetic tests or officer 0) */
    const char *sname = (slot_idx == 0) ? "selected_weapon_id_0" : "selected_weapon_id_1";
    return write_named_sym_verified(symtab, sname, canonical_weapon_id);
}

static int apply_free_prep_2p_split_state(const dw8_mem_scan_symbol_table_t *symtab,
                                          const dw8_nav_prep_targets_t *targets,
                                          uint32_t p1_officer) {
    if (!targets) return 1;
    if (!targets->two_player_split) {
        /* Best-effort ensure 1P state when live Launch.exe globals are mapped */
        uint32_t cur_2p = 0u;
        if (dw8_mem_scan_safe_read(0x00AAD310u, 1u, &cur_2p) && cur_2p != 0u) {
            (void)dw8_mem_scan_safe_write(0x00AAD310u, 1u, 0u);
            (void)dw8_mem_scan_safe_write(0x00C39530u, 2u, 1u);
            (void)dw8_mem_scan_safe_write(0x00C39534u, 2u, 0xFFFFu);
        }
        return 1;
    }

    /* Authentic Launch.exe Free Mode 2P Split-Screen setup (L_0078AB10 & L_006B1144):
     *   0x00AAD310 (u8)  = 1 (2P joined on Free Mode Battle Prep)
     *   0x00C39530 (u16) = 2 (2 active players -> horizontal split-screen viewports)
     *   0x00C39534 (u16) = distinct P2 officer_id in 0..81
     *   *(u8*)(ctrl + 0x172E) = 1 (P2 Ready latch on Free Prep controller) */
    uint32_t p2_off = (p1_officer == 10u) ? 11u : ((p1_officer + 1u) % DW8_NAV_MAX_CANONICAL_OFFICER);
    if (!write_va_u8_verified(0x00AAD310u, 1u)) return 0;
    if (!write_va_u16_verified(0x00C39530u, 2u)) return 0;
    if (!write_va_u16_verified(0x00C39534u, (uint16_t)p2_off)) return 0;
    if (symtab && targets->has_weapon_1) {
        (void)write_officer_weapon_slot(symtab, p2_off, 0, targets->weapon_id_1);
    }

    uint32_t ui_mgr = 0u, ctrl = 0u, vtbl = 0u;
    if (dw8_mem_scan_safe_read(0x00AC20BCu, 4u, &ui_mgr) && ui_mgr != 0u &&
        dw8_mem_scan_safe_read(ui_mgr + 0x755Cu, 4u, &ctrl) && ctrl != 0u &&
        dw8_mem_scan_safe_read(ctrl, 4u, &vtbl) && vtbl == DW8_NAV_SCREEN_FREE_PREP) {
        if (!write_va_u8_verified(ctrl + 0x172Eu, 1u)) return 0;
    }
    return 1;
}

static int default_live_write_prep_slots(void *user_data,
                                         const dw8_mem_scan_symbol_table_t *symtab,
                                         const dw8_nav_prep_targets_t *targets) {
    (void)user_data;
    if (!symtab || !targets) return 0;

    if (targets->has_stage_id) {
        if (!write_named_sym_verified(symtab, "selected_stage_id", targets->stage_id)) {
            return 0;
        }
        /* Keep Free Mode UI stage slot mirror synchronized when present */
        (void)write_named_sym_verified(symtab, "free_prep_stage_slot", targets->stage_id);
    }

    uint32_t eff_officer = 0u;
    if (targets->has_officer_id) {
        if (!write_named_sym_verified(symtab, "selected_officer_id", targets->officer_id)) {
            return 0;
        }
        eff_officer = targets->officer_id;
    } else {
        (void)read_named_sym(symtab, "selected_officer_id", &eff_officer);
    }

    if (targets->has_weapon_0) {
        if (!write_officer_weapon_slot(symtab, eff_officer, 0, targets->weapon_id_0)) {
            return 0;
        }
    }
    if (targets->has_weapon_1) {
        if (!write_officer_weapon_slot(symtab, eff_officer, 1, targets->weapon_id_1)) {
            return 0;
        }
    }
    if (targets->has_difficulty) {
        if (!write_named_sym_verified(symtab, "selected_difficulty", targets->difficulty)) {
            return 0;
        }
        (void)write_named_sym_verified(symtab, "free_prep_difficulty", targets->difficulty);
    }
    if (!apply_free_prep_2p_split_state(symtab, targets, eff_officer)) {
        return 0;
    }
    const char *fast_prep = getenv("DW8_FAST_PREP_CURSOR");
    if (fast_prep && fast_prep[0] == '1') {
        uint32_t scr_id = 0u;
        if (read_named_sym(symtab, "ui_screen_id", &scr_id) &&
            scr_id == DW8_NAV_SCREEN_FREE_PREP) {
            (void)write_named_sym_verified(symtab, "prep_menu_cursor", DW8_NAV_FREE_PREP_START_SLOT);
        }
    }
    return 1;
}

/* ============================================================================
 * 3. Configuration, Symbol Path Resolution, Exit-Slot Guard & Cooldown Injector
 * ============================================================================ */

void dw8_nav_config_set_defaults(dw8_nav_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->goal = DW8_NAV_GOAL_NONE;
    cfg->symbols_json_path = DW8_NAV_DEFAULT_SYMBOLS_PATH;
    cfg->status_json_path = NULL;
    cfg->nav_timeout_frames = DW8_NAV_DEFAULT_TIMEOUT_FRAMES;
    cfg->cooldown_frames = DW8_NAV_DEFAULT_COOLDOWN_FRAMES;
    cfg->hold_frames = DW8_NAV_DEFAULT_HOLD_FRAMES;
    cfg->main_menu_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
    cfg->main_menu_exit_slot = DW8_NAV_MAIN_MENU_EXIT_SLOT;
    cfg->prep_screen_id = DW8_NAV_SCREEN_FREE_PREP;
    cfg->prep_start_slot = DW8_NAV_FREE_PREP_START_SLOT;
    cfg->s6_challenge_hold_frames = 90u;
    cfg->combat_min_draws = 500u;
    cfg->strict_exit_on_fail = 1;
    cfg->post_battle_patrol = 1;
}

static int try_load_symtab_with_exe_fallback(dw8_mem_scan_symbol_table_t *symtab,
                                             const char *path) {
    if (!symtab || !path || !path[0]) return -1;
    if (dw8_mem_scan_import_symbols_json(symtab, path) == 0) {
        return 0;
    }
    if (path[0] == '/') return -1;

    /* Fallback relative to <repo_root> derived from /proc/self/exe (<repo>/build/host_pc/dw8_host_*) */
    char exe_buf[2048];
    ssize_t n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1u);
    if (n <= 0) return -1;
    exe_buf[n] = '\0';
    char *slash1 = strrchr(exe_buf, '/');
    if (!slash1) return -1;
    *slash1 = '\0'; /* .../build/host_pc */
    char cand[4096];
    snprintf(cand, sizeof(cand), "%s/../../%s", exe_buf, path);
    if (dw8_mem_scan_import_symbols_json(symtab, cand) == 0) {
        return 0;
    }
    snprintf(cand, sizeof(cand), "%s/../%s", exe_buf, path);
    return dw8_mem_scan_import_symbols_json(symtab, cand);
}

int dw8_nav_bot_init(dw8_nav_bot_t *bot,
                     const dw8_nav_config_t *cfg,
                     const dw8_mem_scan_symbol_table_t *preloaded_symtab) {
    if (!bot || !cfg) return -1;
    memset(bot, 0, sizeof(*bot));
    bot->cfg = *cfg;

    const char *env_cd = getenv("DW8_NAV_COOLDOWN_FRAMES");
    if (env_cd && env_cd[0]) {
        unsigned long v = strtoul(env_cd, NULL, 10);
        if (v >= DW8_NAV_MIN_COOLDOWN_FRAMES && v <= 120u) {
            bot->cfg.cooldown_frames = (uint32_t)v;
        }
    }
    const char *env_hf = getenv("DW8_NAV_HOLD_FRAMES");
    if (env_hf && env_hf[0]) {
        unsigned long v = strtoul(env_hf, NULL, 10);
        if (v >= 2u && v <= 60u) {
            bot->cfg.hold_frames = (uint32_t)v;
        }
    }

    /* Enforce >= 6-frame key cooldown iron rule */
    if (bot->cfg.cooldown_frames < DW8_NAV_MIN_COOLDOWN_FRAMES) {
        bot->cfg.cooldown_frames = DW8_NAV_MIN_COOLDOWN_FRAMES;
    }
    if (bot->cfg.hold_frames == 0u) {
        bot->cfg.hold_frames = DW8_NAV_DEFAULT_HOLD_FRAMES;
    }
    if (bot->cfg.nav_timeout_frames == 0u) {
        bot->cfg.nav_timeout_frames = DW8_NAV_DEFAULT_TIMEOUT_FRAMES;
    }
    if (bot->cfg.combat_min_draws == 0u) {
        bot->cfg.combat_min_draws = 500u;
    }
    if (bot->cfg.s6_challenge_hold_frames == 0u) {
        bot->cfg.s6_challenge_hold_frames = 3u;
    }

    if (!bot->cfg.io.observe)          bot->cfg.io.observe = default_live_observe;
    if (!bot->cfg.io.inject_key)       bot->cfg.io.inject_key = default_live_inject_key;
    if (!bot->cfg.io.write_prep_slots) bot->cfg.io.write_prep_slots = default_live_write_prep_slots;

    dw8_mem_scan_symtab_init(&bot->symtab);
    if (preloaded_symtab) {
        bot->symtab = *preloaded_symtab;
        bot->symtab_loaded = 1;
    } else if (bot->cfg.symbols_json_path && bot->cfg.symbols_json_path[0]) {
        if (try_load_symtab_with_exe_fallback(&bot->symtab, bot->cfg.symbols_json_path) == 0) {
            bot->symtab_loaded = 1;
        }
    }

    bot->status.goal = bot->cfg.goal;
    bot->status.verdict = (bot->cfg.goal == DW8_NAV_GOAL_NONE)
                              ? DW8_NAV_VERDICT_IDLE
                              : DW8_NAV_VERDICT_IN_PROGRESS;
    snprintf(bot->status.reason, sizeof(bot->status.reason), "%s",
             (bot->cfg.goal == DW8_NAV_GOAL_NONE) ? "idle" : "in_progress");
    bot->prev_screen_id = 0xFFFFFFFFu;
    bot->prev_top_scene_id = 0xFFFFFFFFu;
    bot->initialized = 1;
    return 0;
}

void dw8_nav_bot_destroy(dw8_nav_bot_t *bot) {
    if (!bot) return;
    if (bot->active_key_down && bot->cfg.io.inject_key) {
        bot->cfg.io.inject_key(bot->cfg.io.user_data, bot->active_dik, 0);
        bot->active_key_down = 0;
    }
    bot->initialized = 0;
}

static int is_confirm_dik(uint8_t dik_code) {
    return (dik_code == DW8_NAV_DIK_RETURN ||
            dik_code == DW8_NAV_DIK_J ||
            dik_code == DW8_NAV_DIK_SPACE) ? 1 : 0;
}

int dw8_nav_bot_is_exit_game_slot(const dw8_nav_bot_t *bot,
                                  uint32_t ui_screen_id,
                                  uint32_t menu_cursor) {
    if (!bot) return 0;
    if (ui_screen_id == bot->cfg.main_menu_screen_id ||
        ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU) {
        if (menu_cursor == bot->cfg.main_menu_exit_slot ||
            menu_cursor == DW8_NAV_MAIN_MENU_EXIT_SLOT) {
            return 1;
        }
    }
    return 0;
}

int dw8_nav_bot_request_key(dw8_nav_bot_t *bot,
                            uint32_t frame,
                            uint8_t dik_code,
                            uint32_t ui_screen_id,
                            uint32_t menu_cursor,
                            const char *tag) {
    if (!bot || !bot->initialized) return 0;

    /* HARD GUARD: 100% block Confirm on Main Menu "Exit Game" slot */
    if (is_confirm_dik(dik_code) &&
        dw8_nav_bot_is_exit_game_slot(bot, ui_screen_id, menu_cursor)) {
        bot->status.exit_confirm_blocked++;
        fprintf(stderr,
                "[nav-bot] BLOCKED_EXIT_CONFIRM frame=%u screen=0x%08X cursor=%u dik=0x%02X tag=%s\n",
                frame, ui_screen_id, menu_cursor, (unsigned)dik_code,
                tag ? tag : "confirm");
        return 0;
    }

    if (bot->active_key_down) return 0;
    if (frame < bot->next_allowed_press_frame) return 0;

    bot->active_key_down = 1;
    bot->active_dik = dik_code;
    bot->release_frame = frame + bot->cfg.hold_frames;
    bot->next_allowed_press_frame = bot->release_frame + bot->cfg.cooldown_frames;
    bot->status.keys_injected++;

    if (bot->cfg.io.inject_key) {
        bot->cfg.io.inject_key(bot->cfg.io.user_data, dik_code, 1);
    }
    fprintf(stderr,
            "[nav-bot] frame=%u PRESS dik=0x%02X hold=%u cooldown=%u screen=0x%08X cursor=%u tag=%s\n",
            frame, (unsigned)dik_code, bot->cfg.hold_frames, bot->cfg.cooldown_frames,
            ui_screen_id, menu_cursor, tag ? tag : "step");
    return 1;
}

static void release_expired_key(dw8_nav_bot_t *bot, uint32_t frame) {
    if (bot->active_key_down && frame >= bot->release_frame) {
        if (bot->cfg.io.inject_key) {
            bot->cfg.io.inject_key(bot->cfg.io.user_data, bot->active_dik, 0);
        }
        bot->active_key_down = 0;
    }
}

/* ============================================================================
 * 4. Closed-Loop Menu State Machine & Prep-Slot Injector
 * ============================================================================ */

static uint32_t target_main_menu_slot_for_goal(dw8_nav_goal_t goal, uint32_t stage_substep) {
    switch (goal) {
        case DW8_NAV_GOAL_STORY_PREP:
        case DW8_NAV_GOAL_STORY_BATTLE:     return 0u;
        case DW8_NAV_GOAL_FREE_PREP:
        case DW8_NAV_GOAL_FREE_BATTLE:      return 1u;
        case DW8_NAV_GOAL_AMBITION_PREP:
        case DW8_NAV_GOAL_AMBITION_BATTLE:  return 2u;
        case DW8_NAV_GOAL_CHALLENGE_PREP:
        case DW8_NAV_GOAL_CHALLENGE_BATTLE: return 3u;
        case DW8_NAV_GOAL_GALLERY:          return 4u;
        case DW8_NAV_GOAL_S6_TOUR:          return (stage_substep == 0u) ? 3u : 4u;
        default:                            return 0u;
    }
}

static int is_challenge_screen(const dw8_nav_observation_t *obs) {
    if (obs->ui_screen_ok &&
        (obs->ui_screen_id == DW8_NAV_SCREEN_CHALLENGE ||
         obs->ui_screen_id == 14u || obs->ui_screen_id == 4u)) {
        return 1;
    }
    return 0;
}

static int is_gallery_screen(const dw8_nav_observation_t *obs) {
    if (obs->ui_screen_ok &&
        (obs->ui_screen_id == DW8_NAV_SCREEN_GALLERY ||
         obs->ui_screen_id == 16u || obs->ui_screen_id == 5u)) {
        return 1;
    }
    return 0;
}

static int is_prep_screen_for_goal(const dw8_nav_bot_t *bot, const dw8_nav_observation_t *obs) {
    if (!obs->ui_screen_ok) return 0;
    uint32_t sid = obs->ui_screen_id;
    if (sid == bot->cfg.prep_screen_id ||
        sid == DW8_NAV_SCREEN_FREE_PREP ||
        sid == 6u || sid == 32u) {
        return 1;
    }
    if (bot->cfg.goal == DW8_NAV_GOAL_CHALLENGE_PREP && is_challenge_screen(obs)) {
        return 1;
    }
    return 0;
}

static int is_goal_reached(const dw8_nav_bot_t *bot, const dw8_nav_observation_t *obs) {
    switch (bot->cfg.goal) {
        case DW8_NAV_GOAL_MAIN_MENU:
            return (obs->ui_screen_ok && obs->ui_screen_id == bot->cfg.main_menu_screen_id &&
                    (!obs->dialog_ok || obs->dialog_active == 0u));
        case DW8_NAV_GOAL_STORY_PREP:
        case DW8_NAV_GOAL_FREE_PREP:
        case DW8_NAV_GOAL_AMBITION_PREP:
        case DW8_NAV_GOAL_CHALLENGE_PREP:
            return is_prep_screen_for_goal(bot, obs);
        case DW8_NAV_GOAL_GALLERY:
            return is_gallery_screen(obs);
        case DW8_NAV_GOAL_S6_TOUR:
            return (bot->stage_substep >= 2u && is_gallery_screen(obs) &&
                    bot->screen_stable_frames >= 3u);
        case DW8_NAV_GOAL_STORY_BATTLE:
        case DW8_NAV_GOAL_FREE_BATTLE:
        case DW8_NAV_GOAL_AMBITION_BATTLE:
        case DW8_NAV_GOAL_CHALLENGE_BATTLE:
            if (is_prep_screen_for_goal(bot, obs)) return 0;
            if (obs->ui_screen_ok && obs->ui_screen_id != 0u) return 0;
            if (obs->dshow_playing || !obs->world_3d_ready) return 0;
            /* Gate live battle NAV_PASS on deterministic guest active-gameplay state
             * (*(u32*)0x00ABB7B0 == 6) so vk_adreno and DXVK always reach NAV_PASS
             * on the exact same guest frame regardless of backend draw batching. */
            if (obs->battle_state_ok &&
                !(bot->cfg.goal == DW8_NAV_GOAL_AMBITION_BATTLE &&
                  bot->cfg.prep.has_stage_id && bot->cfg.prep.stage_id == 0u)) {
                return (obs->battle_result_state == 6u && obs->last_draws >= 100u);
            }
            return (obs->last_draws >= bot->cfg.combat_min_draws);
        default:
            return 0;
    }
}

static int goal_needs_prep_writes(const dw8_nav_bot_t *bot) {
    const dw8_nav_prep_targets_t *p = &bot->cfg.prep;
    return (p->has_stage_id || p->has_officer_id ||
            p->has_weapon_0 || p->has_weapon_1 ||
            p->has_difficulty || p->two_player_split) ? 1 : 0;
}

/* Map target Story officer_id / stage_id to Launch.exe Story Faction menu slot
 * (L_007091D0 / L_00460F50 jump table at 0x00460F7C):
 *   0=Wei (魏), 1=Wu (吴), 2=Shu (蜀), 3=Jin (晋),
 *   4=Other (他), 5=Tutorial (教程), 6=Lu Bu (吕布传) */
static uint32_t target_story_faction_for_prep(const dw8_nav_prep_targets_t *p) {
    if (!p) return 0u;
    if (p->has_stage_id) {
        uint32_t st = p->stage_id;
        if ((st >= 230u && st <= 239u) || st == 277u) return 6u; /* Lu Bu XL */
        if (st == 52u) return 3u;                                /* Jin */
    }
    if (p->has_officer_id) {
        uint32_t o = p->officer_id;
        if (o == 16u || o == 26u || o == 80u || o == 81u) return 6u; /* Lu Bu */
        if ((o >= 46u && o <= 57u) || (o >= 73u && o <= 75u)) return 3u; /* Jin */
        if (o == 25u || o == 27u || o == 35u || o == 37u || o == 45u) return 4u; /* Other */
        if ((o >= 5u && o <= 8u) || o == 14u || o == 18u || o == 20u || o == 21u ||
            o == 28u || o == 29u || o == 32u || o == 33u || o == 41u || o == 58u ||
            o == 59u || o == 66u || o == 67u || o == 78u) {
            return 1u; /* Wu */
        }
        if ((o >= 10u && o <= 13u) || o == 17u || o == 19u || o == 24u || o == 30u ||
            o == 31u || o == 36u || o == 40u || o == 42u || (o >= 60u && o <= 64u) ||
            (o >= 68u && o <= 71u) || o == 79u) {
            return 2u; /* Shu */
        }
    }
    return 0u; /* Wei */
}

static void mark_nav_fail(dw8_nav_bot_t *bot, const dw8_nav_observation_t *obs, const char *why) {
    bot->status.verdict = DW8_NAV_VERDICT_NAV_FAIL;
    snprintf(bot->status.reason, sizeof(bot->status.reason), "%s", why ? why : "navigation timeout");
    fprintf(stderr,
            "[nav-bot] NAV_FAIL frame=%u goal=%s ui_screen_id=0x%08X menu_cursor=%u "
            "dialog_active=%u game_mode=%u dshow=%d draws=%u reason=\"%s\"\n",
            obs->frame,
            dw8_nav_goal_name(bot->cfg.goal),
            obs->ui_screen_id,
            obs->menu_cursor,
            obs->dialog_active,
            obs->game_mode,
            obs->dshow_playing,
            obs->last_draws,
            bot->status.reason);
}

static void mark_nav_pass(dw8_nav_bot_t *bot, const dw8_nav_observation_t *obs) {
    bot->status.verdict = DW8_NAV_VERDICT_PASS;
    bot->status.reached_frame = obs->frame;
    snprintf(bot->status.reason, sizeof(bot->status.reason), "target_reached");
    fprintf(stderr,
            "[nav-bot] NAV_PASS frame=%u goal=%s ui_screen_id=0x%08X menu_cursor=%u "
            "draws=%u keys=%u corrections=%u dialogs_dismissed=%u exit_blocked=%u prep_written=%d\n",
            obs->frame,
            dw8_nav_goal_name(bot->cfg.goal),
            obs->ui_screen_id,
            obs->menu_cursor,
            obs->last_draws,
            bot->status.keys_injected,
            bot->status.cursor_corrections,
            bot->status.dialogs_dismissed,
            bot->status.exit_confirm_blocked,
            bot->status.prep_slots_written);
}

static int is_known_live_intermediate_screen(const dw8_nav_bot_t *bot,
                                             const dw8_nav_observation_t *obs) {
    /* Synthetic unit-test sub-screens (1..4, 11..14, 17..31) */
    if (obs->ui_screen_ok) {
        uint32_t sid = obs->ui_screen_id;
        if ((sid >= 1u && sid <= 4u) ||
            (sid >= 11u && sid <= 14u) ||
            (sid >= 17u && sid <= 31u)) {
            return 1;
        }
        /* Live Launch.exe .rdata screen controller vtable in [0x009D3000, 0x00A4A000)
         * after confirming out of Main Menu (Story Faction/Stage/Officer/Camp menus,
         * Ambition/Challenge sub-menus, etc.) */
        if (bot->entered_mode_from_main &&
            sid >= DW8_MEM_SCAN_RDATA_BEGIN &&
            sid < DW8_MEM_SCAN_RDATA_END &&
            sid != bot->cfg.main_menu_screen_id) {
            return 1;
        }
    }
    return 0;
}

dw8_nav_verdict_t dw8_nav_bot_step(dw8_nav_bot_t *bot, uint32_t frame) {
    if (!bot || !bot->initialized || bot->cfg.goal == DW8_NAV_GOAL_NONE) {
        return DW8_NAV_VERDICT_IDLE;
    }

    release_expired_key(bot, frame);

    dw8_nav_observation_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.frame = frame;
    if (bot->cfg.io.observe) {
        (void)bot->cfg.io.observe(bot->cfg.io.user_data, &bot->symtab, frame, &obs);
    }

    bot->status.last_frame = frame;
    bot->status.last_ui_screen_id = obs.ui_screen_id;
    bot->status.last_menu_cursor = obs.menu_cursor;
    bot->status.last_dialog_active = obs.dialog_active;
    bot->status.last_game_mode = obs.game_mode;
    bot->status.last_dshow_playing = obs.dshow_playing;
    bot->status.last_draws = obs.last_draws;

    /* Once terminal (NAV_FAIL or PASS), handle post-reach behavior only */
    if (bot->status.verdict == DW8_NAV_VERDICT_NAV_FAIL) {
        return DW8_NAV_VERDICT_NAV_FAIL;
    }
    if (bot->status.verdict == DW8_NAV_VERDICT_PASS) {
        int combat_owns_inputs = (dw8_combat_global_is_active && dw8_combat_global_is_active()) ? 1 : 0;
        if (!combat_owns_inputs && bot->cfg.io.observe == default_live_observe &&
            obs.world_3d_ready && !obs.dshow_playing &&
            (bot->cfg.goal == DW8_NAV_GOAL_FREE_BATTLE ||
             bot->cfg.goal == DW8_NAV_GOAL_STORY_BATTLE)) {
            static int s_keep_cutscene = -1;
            if (s_keep_cutscene < 0) {
                const char *kc = getenv("DW8_BOT_KEEP_3D_CUTSCENE");
                s_keep_cutscene = (kc && kc[0] == '1') ? 1 : 0;
            }
            if (!s_keep_cutscene &&
                !(bot->cfg.prep.has_stage_id && bot->cfg.prep.stage_id == 12u) &&
                bot->opening_cutscene_skip_step < 4u) {
                uint32_t dt = frame - bot->status.reached_frame;
                if (bot->opening_cutscene_skip_step == 0u && dt >= 36u) {
                    if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_F1, obs.ui_screen_id,
                                                obs.menu_cursor, "skip_3d_cutscene_open_f1")) {
                        bot->opening_cutscene_skip_step = 1u;
                    }
                } else if (bot->opening_cutscene_skip_step == 1u && dt >= 56u) {
                    if (obs.ui_screen_ok && obs.ui_screen_id != 0u) {
                        /* Stage had no 3D cutscene so F1 opened Pause (0x00A1A95C); close Pause with ESCAPE! */
                        if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_ESCAPE, obs.ui_screen_id,
                                                    obs.menu_cursor, "close_accidental_pause_esc")) {
                            bot->opening_cutscene_skip_step = 4u;
                        }
                    } else if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_1, obs.ui_screen_id,
                                                       obs.menu_cursor, "skip_3d_cutscene_select_yes_1")) {
                        bot->opening_cutscene_skip_step = 2u;
                    }
                } else if (bot->opening_cutscene_skip_step == 2u && dt >= 76u) {
                    if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_L, obs.ui_screen_id,
                                                obs.menu_cursor, "skip_3d_cutscene_confirm_yes_l")) {
                        bot->opening_cutscene_skip_step = 4u;
                    }
                }
                return DW8_NAV_VERDICT_PASS;
            }
        }
        if (!combat_owns_inputs && bot->cfg.post_battle_patrol &&
            obs.world_3d_ready && !obs.dshow_playing &&
            (bot->cfg.io.observe != default_live_observe ||
             (frame - bot->status.reached_frame) >= 240u)) {
            uint8_t act = ((frame / 30u) % 2u == 0u) ? DW8_NAV_DIK_W : DW8_NAV_DIK_J;
            (void)dw8_nav_bot_request_key(bot, frame, act, obs.ui_screen_id, obs.menu_cursor, "combat_keepalive");
        } else if (bot->cfg.goal == DW8_NAV_GOAL_S6_TOUR &&
                   bot->stage_substep == 2u &&
                   is_gallery_screen(&obs) &&
                   (frame - bot->status.reached_frame) >= 24u) {
            /* Warm one Gallery sub-panel shader set (Officer Appreciation) cleanly after reaching Gallery */
            if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                        obs.ui_screen_id, obs.menu_cursor, "s6_gallery_subpanel")) {
                bot->stage_substep = 3u;
            }
        }
        return DW8_NAV_VERDICT_PASS;
    }

    /* Track screen stability */
    uint32_t eff_screen_key = obs.ui_screen_ok ? obs.ui_screen_id
                                               : (obs.top_scene_ok ? (0xF0000000u | obs.top_scene_id) : 0xFFFFFFFFu);
    if (eff_screen_key != 0xFFFFFFFFu && eff_screen_key == bot->prev_screen_id) {
        bot->screen_stable_frames++;
    } else {
        bot->prev_screen_id = eff_screen_key;
        bot->screen_stable_frames = 1u;
        bot->confirm_fires_on_screen = 0u;
    }

    /* Check goal completion BEFORE timeout check on exact deadline frame */
    if (is_goal_reached(bot, &obs)) {
        mark_nav_pass(bot, &obs);
        return DW8_NAV_VERDICT_PASS;
    }

    /* Strict timeout -> NAV_FAIL (never fake PASS!) */
    if (frame >= bot->cfg.nav_timeout_frames) {
        mark_nav_fail(bot, &obs, "exceeded nav_timeout_frames without reaching target state");
        return DW8_NAV_VERDICT_NAV_FAIL;
    }

    /* Priority 1: Active DirectShow FMV -> auto-skip with SPACE */
    if (obs.dshow_playing) {
        (void)dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_SPACE,
                                      obs.ui_screen_id, obs.menu_cursor, "skip_fmv");
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 2: Unexpected confirmation/modal dialog -> auto-dismiss with ESCAPE */
    if (obs.dialog_ok && obs.dialog_active != 0u) {
        if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_ESCAPE,
                                    obs.ui_screen_id, obs.menu_cursor, "dismiss_dialog")) {
            bot->status.dialogs_dismissed++;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Wait at least 3 stable frames on a newly entered 2D screen before acting */
    if (bot->screen_stable_frames < 3u) {
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 3: S6 Tour sub-stage transition (Challenge menu -> hold -> ESC back to Main Menu -> Gallery) */
    if (bot->cfg.goal == DW8_NAV_GOAL_S6_TOUR) {
        if (bot->stage_substep == 0u && is_challenge_screen(&obs)) {
            if (bot->screen_stable_frames < bot->cfg.s6_challenge_hold_frames) {
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
            bot->stage_substep = 1u;
            bot->substep_enter_frame = frame;
        }
        if (bot->stage_substep == 1u) {
            if (obs.ui_screen_ok && obs.ui_screen_id == bot->cfg.main_menu_screen_id) {
                bot->stage_substep = 2u;
                bot->substep_enter_frame = frame;
            } else {
                (void)dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_ESCAPE,
                                              obs.ui_screen_id, obs.menu_cursor, "s6_back_to_main");
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
        }
    }

    /* Priority 4: Stage 2 (D-20 / RT-C09) Pre-Battle Preparation Screen */
    if (is_prep_screen_for_goal(bot, &obs)) {
        bot->status.prep_reached = 1;

        /* If an accidental sub-picker overlay is open on Free Prep (substate != 0), back out with ESCAPE */
        if (obs.substate_ok && obs.screen_substate != 0u) {
            (void)dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_ESCAPE,
                                          obs.ui_screen_id, obs.menu_cursor, "prep_close_suboverlay");
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }

        if (!bot->status.prep_slots_written && goal_needs_prep_writes(bot)) {
            if (!bot->cfg.io.write_prep_slots ||
                !bot->cfg.io.write_prep_slots(bot->cfg.io.user_data, &bot->symtab, &bot->cfg.prep)) {
                mark_nav_fail(bot, &obs, "failed to write/verify pre-battle preparation slots");
                return DW8_NAV_VERDICT_NAV_FAIL;
            }
            bot->status.prep_slots_written = 1;
            if (obs.ui_screen_ok && obs.ui_screen_id == DW8_NAV_SCREEN_FREE_PREP) {
                uint32_t refreshed_cur = 0u;
                if (read_named_sym(&bot->symtab, "prep_menu_cursor", &refreshed_cur)) {
                    obs.menu_cursor = refreshed_cur;
                    obs.menu_cursor_ok = 1;
                }
            }
            fprintf(stderr,
                    "[nav-bot] PREP_SLOTS_WRITTEN frame=%u stage=%u(set=%d) officer=%u(set=%d) "
                    "wpn0=%u(set=%d) wpn1=%u(set=%d) diff=%u(set=%d)\n",
                    frame,
                    bot->cfg.prep.stage_id, bot->cfg.prep.has_stage_id,
                    bot->cfg.prep.officer_id, bot->cfg.prep.has_officer_id,
                    bot->cfg.prep.weapon_id_0, bot->cfg.prep.has_weapon_0,
                    bot->cfg.prep.weapon_id_1, bot->cfg.prep.has_weapon_1,
                    bot->cfg.prep.difficulty, bot->cfg.prep.has_difficulty);
        }

        /* Keep P2 Ready byte latched on Free Prep before confirming Start Battle in 2P mode */
        if (bot->cfg.prep.two_player_split && bot->cfg.io.write_prep_slots == default_live_write_prep_slots) {
            uint32_t eff_off = bot->cfg.prep.has_officer_id ? bot->cfg.prep.officer_id : 0u;
            (void)apply_free_prep_2p_split_state(&bot->symtab, &bot->cfg.prep, eff_off);
        }

        /* On prep screen, align cursor to prep_start_slot (6 = "开始战斗" on Free Prep) then Confirm */
        uint32_t start_slot = bot->cfg.prep_start_slot;
        if (obs.menu_cursor_ok && obs.menu_cursor != start_slot) {
            uint8_t dir = (obs.menu_cursor < start_slot) ? DW8_NAV_DIK_DOWN : DW8_NAV_DIK_UP;
            if (dw8_nav_bot_request_key(bot, frame, dir,
                                        obs.ui_screen_id, obs.menu_cursor, "prep_align_start")) {
                bot->status.cursor_corrections++;
            }
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        (void)dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                      obs.ui_screen_id, obs.menu_cursor, "prep_start_battle");
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 5: Main Menu closed-loop cursor alignment (with hard Exit Game protection) */
    if (obs.ui_screen_ok && obs.ui_screen_id == bot->cfg.main_menu_screen_id) {
        /* Wait until Main Menu wheel intro/transition settles (substate == 3 on Launch.exe).
         * If an informational unlock/DLC notification overlay keeps Main Menu in substate != 3
         * (and != 0x0D Exit Game) for >= 24 stable frames, dismiss it with RETURN. */
        if (obs.substate_ok && obs.ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU &&
            obs.screen_substate != 3u) {
            uint32_t notice_wait = (bot->cfg.cooldown_frames <= 9u) ? 8u : 24u;
            if (obs.screen_substate != 0x0Du && bot->screen_stable_frames >= notice_wait) {
                (void)dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                              obs.ui_screen_id, obs.menu_cursor,
                                              "main_menu_dismiss_notice");
            }
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        uint32_t target_slot = target_main_menu_slot_for_goal(bot->cfg.goal, bot->stage_substep);
        if (!obs.menu_cursor_ok) {
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        if (obs.menu_cursor != target_slot) {
            /* If cursor is on Exit Game (slot 8 / >=7), press DOWN once to wrap safely onto slot 0 (Story);
             * never press UP from slot 0 across slot 8! */
            uint8_t move_dik;
            if (dw8_nav_bot_is_exit_game_slot(bot, obs.ui_screen_id, obs.menu_cursor) ||
                obs.menu_cursor >= 7u) {
                move_dik = DW8_NAV_DIK_DOWN;
            } else {
                move_dik = (obs.menu_cursor < target_slot) ? DW8_NAV_DIK_DOWN : DW8_NAV_DIK_UP;
            }
            if (dw8_nav_bot_request_key(bot, frame, move_dik,
                                        obs.ui_screen_id, obs.menu_cursor, "main_menu_align")) {
                bot->status.cursor_corrections++;
            }
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        /* Cursor == target_slot: safe to Confirm (request_key still double-checks Exit Game guard) */
        if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                    obs.ui_screen_id, obs.menu_cursor, "main_menu_confirm")) {
            bot->entered_mode_from_main = 1;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 6: 2D Battle Loading screen "Start Battle" prompt (0x00A15634) &
     * 3D Camp / Pre-Battle 3D Briefing / Cutscene (< combat_min_draws).
     * On 0x00A15634, background LINKDATA decompression sets world_3d_ready=1 and waits
     * for RETURN ("开始战斗"); under DW8_DETERMINISTIC=1 we quantize that confirm press
     * to a 32-frame grid (frame >= 526, frame % 32 == 14 -> 526, 558, ...) so GPU vk_adreno
     * and CPU Lavapipe DXVK always enter 3D battle on the exact same guest frame. */
    if (obs.ui_screen_ok && obs.ui_screen_id == 0x00A15634u) {
        if (!obs.world_3d_ready) {
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        static int s_det_nav = -1;
        if (s_det_nav < 0) {
            const char *de = getenv("DW8_DETERMINISTIC");
            s_det_nav = (de && de[0] == '1') ? 1 : 0;
        }
        if (s_det_nav > 0 && (bot->screen_stable_frames < 110u || (frame % 32u) != 14u)) {
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                    obs.ui_screen_id, obs.menu_cursor, "loading_start_battle")) {
            bot->confirm_fires_on_screen++;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }
    if (obs.world_3d_ready) {
        uint8_t k = (bot->confirm_fires_on_screen % 2u == 0u) ? DW8_NAV_DIK_SPACE : DW8_NAV_DIK_RETURN;
        if (dw8_nav_bot_request_key(bot, frame, k,
                                    obs.ui_screen_id, obs.menu_cursor, "skip_3d_cutscene")) {
            bot->confirm_fires_on_screen++;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 7: Boot/Title Prompt (live top_scene_id == 1 before UI controller spawns, or test screen 0/15) */
    if ((!obs.ui_screen_ok && obs.top_scene_ok && obs.top_scene_id == 1u && frame >= 60u) ||
        (obs.ui_screen_ok && (obs.ui_screen_id == 0u || obs.ui_screen_id == 15u))) {
        uint8_t k = (bot->confirm_fires_on_screen % 2u == 0u) ? DW8_NAV_DIK_SPACE : DW8_NAV_DIK_RETURN;
        if (dw8_nav_bot_request_key(bot, frame, k,
                                    obs.ui_screen_id, obs.menu_cursor, "title_advance")) {
            bot->confirm_fires_on_screen++;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Priority 7b: Story Mode Faction & Start-From-Beginning selector (0x00A15358, L_00747370) */
    if (obs.ui_screen_ok && obs.ui_screen_id == DW8_NAV_SCREEN_STORY_MENU &&
        (bot->cfg.goal == DW8_NAV_GOAL_STORY_BATTLE || bot->cfg.goal == DW8_NAV_GOAL_STORY_PREP)) {
        if (obs.substate_ok && (obs.screen_substate == 1u || obs.screen_substate == 2u)) {
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        if (obs.story_level_ok && obs.story_level == 2u &&
            obs.story_faction_ok && obs.story_faction_cursor <= 6u) {
            uint32_t target_faction = target_story_faction_for_prep(&bot->cfg.prep);
            if (obs.story_faction_cursor != target_faction) {
                uint8_t dir = (obs.story_faction_cursor < target_faction)
                                  ? DW8_NAV_DIK_DOWN : DW8_NAV_DIK_UP;
                if (dw8_nav_bot_request_key(bot, frame, dir,
                                            obs.ui_screen_id, obs.story_faction_cursor,
                                            "story_faction_align")) {
                    bot->status.cursor_corrections++;
                }
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
            if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                        obs.ui_screen_id, obs.story_faction_cursor,
                                        "story_faction_confirm")) {
                bot->confirm_fires_on_screen++;
            }
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
        if (obs.story_level_ok && obs.story_level == 3u &&
            obs.menu_cursor_ok && obs.menu_cursor > 0u && obs.menu_cursor <= 2u) {
            /* Align from "Continue" (slot 1) to "Start from Beginning" (slot 0) so opening FMV plays */
            if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_UP,
                                        obs.ui_screen_id, obs.menu_cursor,
                                        "story_start_from_beginning_align")) {
                bot->status.cursor_corrections++;
            }
            return DW8_NAV_VERDICT_IN_PROGRESS;
        }
    }

    /* Priority 7c: Story Stage Select Grid & Play-Mode Popup (0x00A151F8, L_00747DD0 / L_00747780 / L_00747490)
     * Entered directly by "Other" (他传, faction==4) Story Mode:
     *   - [ctrl + 0x38C] == 0: 28-node stage grid ([ctrl + 0x384] slot, [ctrl + 0x368 + s] u8 unlocked,
     *                          [ctrl + 0x20 + s*4] u32 stage_id).
     *   - [ctrl + 0x38C] == 1: Play-Mode popup ([[ctrl + 0x10] + 0x24] cursor; slot 1 enters Officer Select
     *                          without triggering overwrite-save confirmation dialog).
     *   - [ctrl + 0x38C] == 3: Embedded Officer Select ([ctrl + 0x8660], vtable 0x00A1503C). */
    if (obs.ui_screen_ok && obs.ui_screen_id == DW8_NAV_SCREEN_STORY_STAGE_SEL &&
        (bot->cfg.goal == DW8_NAV_GOAL_STORY_BATTLE || bot->cfg.goal == DW8_NAV_GOAL_STORY_PREP)) {
        uint32_t ui_mgr = 0u, ctrl = 0u, sub = 0u, wptr = 0u;
        if (dw8_mem_scan_safe_read(0x00AC20BCu, 4u, &ui_mgr) && ui_mgr != 0u &&
            dw8_mem_scan_safe_read(ui_mgr + 0x755Cu, 4u, &ctrl) && ctrl != 0u &&
            dw8_mem_scan_safe_read(ctrl + 0x38Cu, 4u, &sub)) {
            (void)dw8_mem_scan_safe_read(ctrl + 0x10u, 4u, &wptr);
            if (sub == 0u) {
                uint32_t cur_slot = 0u;
                (void)dw8_mem_scan_safe_read(ctrl + 0x384u, 4u, &cur_slot);
                uint32_t unlocked_slots[28];
                uint32_t n_unlocked = 0u;
                int exact_slot = -1;
                for (uint32_t s = 0u; s < 28u; ++s) {
                    uint32_t unl = 0u, stg = 0xFFFFFFFFu;
                    if (dw8_mem_scan_safe_read(ctrl + 0x368u + s, 1u, &unl) && (unl & 0xFFu) != 0u) {
                        unlocked_slots[n_unlocked++] = s;
                        if (bot->cfg.prep.has_stage_id &&
                            dw8_mem_scan_safe_read(ctrl + 0x20u + s * 4u, 4u, &stg) &&
                            stg == bot->cfg.prep.stage_id && exact_slot < 0) {
                            exact_slot = (int)s;
                        }
                    }
                }
                if (n_unlocked > 0u) {
                    uint32_t target_slot = (exact_slot >= 0)
                                               ? (uint32_t)exact_slot
                                               : unlocked_slots[bot->cfg.prep.has_stage_id
                                                                    ? (bot->cfg.prep.stage_id % n_unlocked)
                                                                    : 0u];
                    if (cur_slot != target_slot) {
                        (void)dw8_mem_scan_safe_write(ctrl + 0x384u, 4u, target_slot);
                        if (wptr != 0u) {
                            (void)dw8_mem_scan_safe_write(wptr + 0x1Cu, 4u, target_slot);
                        }
                        cur_slot = target_slot;
                    }
                }
                if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                            obs.ui_screen_id, cur_slot,
                                            "story_stage_grid_confirm")) {
                    bot->confirm_fires_on_screen = 0u;
                }
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
            if (sub == 1u) {
                uint32_t pcur = 0u;
                if (wptr != 0u) {
                    (void)dw8_mem_scan_safe_read(wptr + 0x24u, 4u, &pcur);
                }
                if (pcur == 0u && bot->confirm_fires_on_screen == 0u) {
                    if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_DOWN,
                                                obs.ui_screen_id, pcur,
                                                "story_stage_popup_select_free_play")) {
                        bot->status.cursor_corrections++;
                        bot->confirm_fires_on_screen = 1u;
                    }
                    return DW8_NAV_VERDICT_IN_PROGRESS;
                }
                if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                            obs.ui_screen_id, pcur,
                                            "story_stage_popup_confirm")) {
                    bot->confirm_fires_on_screen++;
                }
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
            if (sub == 3u) {
                if (!bot->status.prep_slots_written && bot->cfg.prep.has_officer_id) {
                    uint32_t eff_off = bot->cfg.prep.officer_id;
                    if (bot->cfg.prep.has_weapon_0) {
                        (void)write_officer_weapon_slot(&bot->symtab, eff_off, 0, bot->cfg.prep.weapon_id_0);
                    }
                    if (bot->cfg.prep.has_weapon_1) {
                        (void)write_officer_weapon_slot(&bot->symtab, eff_off, 1, bot->cfg.prep.weapon_id_1);
                    }
                    bot->status.prep_slots_written = 1;
                }
                if (dw8_nav_bot_request_key(bot, frame, DW8_NAV_DIK_RETURN,
                                            obs.ui_screen_id, obs.menu_cursor,
                                            "story_officer_select_confirm")) {
                    bot->confirm_fires_on_screen++;
                }
                return DW8_NAV_VERDICT_IN_PROGRESS;
            }
        }
    }

    /* Priority 8: Known intermediate mode sub-menus (Story Faction/Stage/Officer/Camp 2D menus, etc.) */
    if (is_known_live_intermediate_screen(bot, &obs)) {
        uint8_t k = (bot->confirm_fires_on_screen % 4u == 3u) ? DW8_NAV_DIK_SPACE : DW8_NAV_DIK_RETURN;
        if (dw8_nav_bot_request_key(bot, frame, k,
                                    obs.ui_screen_id, obs.menu_cursor, "submenu_advance")) {
            bot->confirm_fires_on_screen++;
        }
        return DW8_NAV_VERDICT_IN_PROGRESS;
    }

    /* Unknown / unreachable screen ID: do NOT guess blind keys; wait until timeout -> NAV_FAIL */
    return DW8_NAV_VERDICT_IN_PROGRESS;
}

void dw8_nav_bot_get_instance_status(const dw8_nav_bot_t *bot, dw8_nav_status_t *out_status) {
    if (!out_status) return;
    if (!bot) {
        memset(out_status, 0, sizeof(*out_status));
        return;
    }
    *out_status = bot->status;
}

int dw8_nav_bot_write_status_json(const dw8_nav_status_t *st, const char *json_path) {
    if (!st || !json_path || !json_path[0]) return -1;
    FILE *fp = fopen(json_path, "wb");
    if (!fp) return -1;
    fprintf(fp, "{\n");
    fprintf(fp, "  \"schema_version\": \"dw8-nav-status/v1\",\n");
    fprintf(fp, "  \"verdict\": \"%s\",\n", dw8_nav_verdict_name(st->verdict));
    fprintf(fp, "  \"goal\": \"%s\",\n", dw8_nav_goal_name(st->goal));
    fprintf(fp, "  \"last_frame\": %u,\n", st->last_frame);
    fprintf(fp, "  \"reached_frame\": %u,\n", st->reached_frame);
    fprintf(fp, "  \"last_ui_screen_id\": %u,\n", st->last_ui_screen_id);
    fprintf(fp, "  \"last_ui_screen_hex\": \"0x%08X\",\n", st->last_ui_screen_id);
    fprintf(fp, "  \"last_menu_cursor\": %u,\n", st->last_menu_cursor);
    fprintf(fp, "  \"last_dialog_active\": %u,\n", st->last_dialog_active);
    fprintf(fp, "  \"last_game_mode\": %u,\n", st->last_game_mode);
    fprintf(fp, "  \"last_dshow_playing\": %s,\n", st->last_dshow_playing ? "true" : "false");
    fprintf(fp, "  \"last_draws\": %u,\n", st->last_draws);
    fprintf(fp, "  \"keys_injected\": %u,\n", st->keys_injected);
    fprintf(fp, "  \"cursor_corrections\": %u,\n", st->cursor_corrections);
    fprintf(fp, "  \"dialogs_dismissed\": %u,\n", st->dialogs_dismissed);
    fprintf(fp, "  \"exit_confirm_blocked\": %u,\n", st->exit_confirm_blocked);
    fprintf(fp, "  \"prep_reached\": %s,\n", st->prep_reached ? "true" : "false");
    fprintf(fp, "  \"prep_slots_written\": %s,\n", st->prep_slots_written ? "true" : "false");
    fprintf(fp, "  \"reason\": \"%s\"\n", st->reason);
    fprintf(fp, "}\n");
    return (fclose(fp) == 0) ? 0 : -1;
}

/* ============================================================================
 * 5. Global Host Runtime Singleton
 * ============================================================================ */

static dw8_nav_bot_t g_nav_bot;
static int           g_nav_env_checked = 0;
static int           g_nav_finalized = 0;
static int           g_nav_atexit_registered = 0;
static char          g_nav_sym_path_buf[1024] = "";
static char          g_nav_status_path_buf[1024] = "";

static void nav_global_atexit_hook(void) {
    if (!dw8_nav_global_is_active() || g_nav_finalized) return;
    int rc = dw8_nav_global_finalize();
    if (rc != 0) {
        fflush(NULL);
        _Exit(rc);
    }
}

int dw8_nav_global_configure(const dw8_nav_config_t *cfg) {
    g_nav_env_checked = 1;
    g_nav_finalized = 0;
    if (!cfg || cfg->goal == DW8_NAV_GOAL_NONE) {
        dw8_nav_bot_destroy(&g_nav_bot);
        memset(&g_nav_bot, 0, sizeof(g_nav_bot));
        return 0;
    }

    if (!g_nav_atexit_registered) {
        atexit(nav_global_atexit_hook);
        g_nav_atexit_registered = 1;
    }

    dw8_nav_config_t local_cfg = *cfg;
    if (cfg->symbols_json_path && cfg->symbols_json_path[0]) {
        snprintf(g_nav_sym_path_buf, sizeof(g_nav_sym_path_buf), "%s", cfg->symbols_json_path);
        local_cfg.symbols_json_path = g_nav_sym_path_buf;
    }
    if (cfg->status_json_path && cfg->status_json_path[0]) {
        snprintf(g_nav_status_path_buf, sizeof(g_nav_status_path_buf), "%s", cfg->status_json_path);
        local_cfg.status_json_path = g_nav_status_path_buf;
    }

    if (dw8_nav_bot_init(&g_nav_bot, &local_cfg, NULL) != 0) {
        return 2;
    }
    if (!g_nav_bot.symtab_loaded) {
        fprintf(stderr, "[nav-bot] ERROR: failed to load guest symbols JSON '%s'\n",
                local_cfg.symbols_json_path ? local_cfg.symbols_json_path : "<null>");
        dw8_nav_bot_destroy(&g_nav_bot);
        return 2;
    }
    fprintf(stderr,
            "[nav-bot] Initialized goal=%s symbols='%s' (%zu symbols) timeout=%u cooldown=%u\n",
            dw8_nav_goal_name(g_nav_bot.cfg.goal),
            local_cfg.symbols_json_path,
            g_nav_bot.symtab.count,
            g_nav_bot.cfg.nav_timeout_frames,
            g_nav_bot.cfg.cooldown_frames);
    return 0;
}

static int env_parse_u32(const char *name, uint32_t *out) {
    const char *v = getenv(name);
    if (!v || !v[0]) return 0;
    char *endp = NULL;
    errno = 0;
    unsigned long ul = strtoul(v, &endp, 0);
    if (errno != 0 || !endp || *endp != '\0') return -1;
    *out = (uint32_t)ul;
    return 1;
}

int dw8_nav_global_configure_from_env(void) {
    if (g_nav_env_checked) return 0;
    g_nav_env_checked = 1;
    const char *env_goal = getenv("DW8_NAV_GOAL");
    if (!env_goal || !env_goal[0]) return 0;

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    if (!dw8_nav_parse_goal(env_goal, &cfg.goal)) {
        fprintf(stderr, "[nav-bot] ERROR: invalid DW8_NAV_GOAL='%s'\n", env_goal);
        return 2;
    }
    const char *env_syms = getenv("DW8_GUEST_SYMBOLS");
    if (env_syms && env_syms[0]) cfg.symbols_json_path = env_syms;
    const char *env_st = getenv("DW8_NAV_STATUS_JSON");
    if (env_st && env_st[0]) cfg.status_json_path = env_st;

    uint32_t tmp = 0u;
    if (env_parse_u32("DW8_NAV_TIMEOUT_FRAMES", &tmp) == 1) cfg.nav_timeout_frames = tmp;
    if (env_parse_u32("DW8_NAV_COOLDOWN_FRAMES", &tmp) == 1) cfg.cooldown_frames = tmp;
    if (env_parse_u32("DW8_NAV_STAGE_ID", &tmp) == 1)      { cfg.prep.has_stage_id = 1; cfg.prep.stage_id = tmp; }
    if (env_parse_u32("DW8_NAV_OFFICER_ID", &tmp) == 1)    { cfg.prep.has_officer_id = 1; cfg.prep.officer_id = tmp; }
    if (env_parse_u32("DW8_NAV_WEAPON_0", &tmp) == 1)      { cfg.prep.has_weapon_0 = 1; cfg.prep.weapon_id_0 = tmp; }
    if (env_parse_u32("DW8_NAV_WEAPON_1", &tmp) == 1)      { cfg.prep.has_weapon_1 = 1; cfg.prep.weapon_id_1 = tmp; }
    if (env_parse_u32("DW8_NAV_DIFFICULTY", &tmp) == 1)    { cfg.prep.has_difficulty = 1; cfg.prep.difficulty = tmp; }
    if (env_parse_u32("DW8_NAV_2P", &tmp) == 1)            { cfg.prep.two_player_split = (tmp != 0u) ? 1 : 0; }
    if (env_parse_u32("DW8_NAV_STRICT_EXIT", &tmp) == 1)   { cfg.strict_exit_on_fail = (tmp != 0u) ? 1 : 0; }

    return dw8_nav_global_configure(&cfg);
}

int dw8_nav_global_is_active(void) {
    return (g_nav_bot.initialized && g_nav_bot.cfg.goal != DW8_NAV_GOAL_NONE) ? 1 : 0;
}

void dw8_nav_global_on_tick(uint32_t frame) {
    if (!g_nav_env_checked) {
        if (dw8_nav_global_configure_from_env() != 0) {
            exit(2);
        }
    }
    if (!dw8_nav_global_is_active()) return;
    dw8_nav_verdict_t v = dw8_nav_bot_step(&g_nav_bot, frame);
    if (v == DW8_NAV_VERDICT_NAV_FAIL && g_nav_bot.cfg.strict_exit_on_fail) {
        int rc = dw8_nav_global_finalize();
        exit(rc != 0 ? rc : 3);
    }
}

void dw8_nav_global_get_status(dw8_nav_status_t *out_status) {
    dw8_nav_bot_get_instance_status(&g_nav_bot, out_status);
}

int dw8_nav_global_rearm_next_battle(const dw8_nav_prep_targets_t *next_prep,
                                     uint32_t current_frame,
                                     uint32_t per_battle_timeout_frames) {
    if (!g_nav_bot.initialized || !next_prep) return -1;
    if (g_nav_bot.active_key_down) {
        if (g_nav_bot.cfg.io.inject_key) {
            g_nav_bot.cfg.io.inject_key(g_nav_bot.cfg.io.user_data, g_nav_bot.active_dik, 0);
        }
        g_nav_bot.active_key_down = 0;
    }
    uint32_t budget = per_battle_timeout_frames ? per_battle_timeout_frames : DW8_NAV_DEFAULT_TIMEOUT_FRAMES;
    g_nav_bot.cfg.prep                = *next_prep;
    g_nav_bot.cfg.nav_timeout_frames  = current_frame + budget;
    g_nav_bot.status.verdict          = DW8_NAV_VERDICT_IN_PROGRESS;
    g_nav_bot.status.reached_frame    = 0u;
    g_nav_bot.status.prep_reached     = 0;
    g_nav_bot.status.prep_slots_written = 0;
    snprintf(g_nav_bot.status.reason, sizeof(g_nav_bot.status.reason), "rearmed_next_battle");

    g_nav_bot.next_allowed_press_frame = current_frame + g_nav_bot.cfg.cooldown_frames;
    g_nav_bot.prev_screen_id           = 0xFFFFFFFFu;
    g_nav_bot.screen_stable_frames     = 0u;
    g_nav_bot.confirm_fires_on_screen    = 0u;
    g_nav_bot.entered_mode_from_main     = 1;
    g_nav_bot.opening_cutscene_skip_step = 0u;
    g_nav_finalized                      = 0;
    return 0;
}

int dw8_nav_global_finalize(void) {
    if (g_nav_finalized || !dw8_nav_global_is_active()) return 0;
    g_nav_finalized = 1;

    if (g_nav_bot.status.verdict == DW8_NAV_VERDICT_IN_PROGRESS) {
        dw8_nav_observation_t obs;
        memset(&obs, 0, sizeof(obs));
        obs.frame = g_nav_bot.status.last_frame;
        obs.ui_screen_id = g_nav_bot.status.last_ui_screen_id;
        obs.menu_cursor = g_nav_bot.status.last_menu_cursor;
        obs.dialog_active = g_nav_bot.status.last_dialog_active;
        obs.game_mode = g_nav_bot.status.last_game_mode;
        obs.dshow_playing = g_nav_bot.status.last_dshow_playing;
        obs.last_draws = g_nav_bot.status.last_draws;
        mark_nav_fail(&g_nav_bot, &obs, "host exited before reaching target navigation goal");
    }

    if (g_nav_bot.cfg.status_json_path && g_nav_bot.cfg.status_json_path[0]) {
        (void)dw8_nav_bot_write_status_json(&g_nav_bot.status, g_nav_bot.cfg.status_json_path);
    }

    fprintf(stderr,
            "[nav-bot] SUMMARY verdict=%s goal=%s reached_frame=%u last_frame=%u "
            "last_screen=0x%08X last_cursor=%u last_dialog=%u keys=%u "
            "corrections=%u dialogs_dismissed=%u exit_blocked=%u prep_written=%d\n",
            dw8_nav_verdict_name(g_nav_bot.status.verdict),
            dw8_nav_goal_name(g_nav_bot.status.goal),
            g_nav_bot.status.reached_frame,
            g_nav_bot.status.last_frame,
            g_nav_bot.status.last_ui_screen_id,
            g_nav_bot.status.last_menu_cursor,
            g_nav_bot.status.last_dialog_active,
            g_nav_bot.status.keys_injected,
            g_nav_bot.status.cursor_corrections,
            g_nav_bot.status.dialogs_dismissed,
            g_nav_bot.status.exit_confirm_blocked,
            g_nav_bot.status.prep_slots_written);

    if (g_nav_bot.status.verdict == DW8_NAV_VERDICT_NAV_FAIL &&
        g_nav_bot.cfg.strict_exit_on_fail) {
        return 3;
    }
    return 0;
}

void dw8_nav_global_shutdown(void) {
    (void)dw8_nav_global_finalize();
    dw8_nav_bot_destroy(&g_nav_bot);
    memset(&g_nav_bot, 0, sizeof(g_nav_bot));
    g_nav_env_checked = 0;
    g_nav_finalized = 0;
    g_nav_sym_path_buf[0] = '\0';
    g_nav_status_path_buf[0] = '\0';
}

#endif /* DW8_TEST_AUTOMATION */
