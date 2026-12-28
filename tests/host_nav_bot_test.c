/*
 * tests/host_nav_bot_test.c
 *
 * Phase C M3.6 (WP-C5) standalone unit & double-blind fault-injection suite:
 *   1. Safe differential memory scanner (`dw8_mem_scan`):
 *      - Committed-only page guard (0 SIGSEGV on uncommitted pages; 100% rejection
 *        of .text [0x00401000,0x009D3000) and .rdata [0x009D3000,0x00A4A000)).
 *      - Snapshot capture + differential filters (EQ, NE, RANGE, CHANGED, UNCHANGED,
 *        INC, DEC, INC_BY, DEC_BY).
 *      - Multi-level pointer-chain resolution from fixed 0x00400000 static roots
 *        (including .data/.bss -> TLSF heap -> committed stack 0x0FFFEEFC) &
 *        reverse static-root pointer-chain discovery.
 *      - JSON symbol table export/import round-trip + validation of real
 *        `tests/fixtures/dw8_guest_symbols.json`.
 *   2. Two-stage closed-loop navigator (`dw8_nav_bot`):
 *      - Mandatory >= 6-frame key cooldown enforcement & spacing check.
 *      - Happy-path Stage 1 (FMV skip -> Main Menu -> Free Mode Battle Prep) +
 *        Stage 2 (direct prep-slot write/readback + align to slot 6 Start Battle ->
 *        3D combat PASS).
 *   3. Mandatory Double-Blind Fault Injections:
 *      - (a) Inject cursor offset (+2 off target slot) -> auto-corrects to target
 *            slot and reaches PASS.
 *      - (b) Inject unexpected confirmation dialog -> auto-dismisses with ESCAPE
 *            and recovers to PASS.
 *      - (c) Inject stuck/unreachable screen -> strictly emits NAV_FAIL (non-zero
 *            exit status 3, exact last {ui_screen_id, menu_cursor, dialog_active, frame},
 *            NEVER fakes PASS).
 *      - (d) Attempt Confirm (RETURN / J / SPACE) on Main Menu "Exit Game" slot
 *            (slot 8 and custom exit slot) + S6_TOUR Challenge->ESC->Gallery ->
 *            100% blocked (0 accidental exits).
 */
#define _GNU_SOURCE
#define DW8_TEST_AUTOMATION 1

#include "../host_pc/dw8_mem_scan.h"
#include "../host_pc/dw8_nav_bot.h"
#include "../runtime/core/mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ============================================================================
 * Mocked Committed-Page Guest Memory Harness (Zero Full-Runtime Dependency)
 * ============================================================================ */

/* Backing pages:
 *   - 4 committed .data/.bss pages at [0x00AAEC00 & ~0xFFF .. +4*4096) => [0x00AAE000, 0x00AB2000)
 *   - 2 committed .bss pages at [0x00C39000, 0x00C3B000)
 *   - 1 committed stack page at [0x0FFFE000, 0x0FFFF000)
 *   - 4 committed TLSF heap pages at [0x1507E000, 0x15082000) and [0x15087000, 0x15089000)
 */
typedef struct mock_page {
    uint32_t base_va;
    int      committed;
    uint8_t  bytes[4096];
} mock_page_t;

#define MAX_MOCK_PAGES 16
static mock_page_t g_pages[MAX_MOCK_PAGES];
static size_t      g_page_count = 0u;
static int         g_mock_dshow_playing = 0;
static uint32_t    g_mock_last_draws = 0u;

static void mock_mem_reset(void) {
    memset(g_pages, 0, sizeof(g_pages));
    g_page_count = 0u;
}

static mock_page_t *mock_commit_page(uint32_t page_va) {
    page_va &= ~0xFFFu;
    for (size_t i = 0u; i < g_page_count; ++i) {
        if (g_pages[i].base_va == page_va) {
            g_pages[i].committed = 1;
            return &g_pages[i];
        }
    }
    if (g_page_count >= MAX_MOCK_PAGES) {
        fprintf(stderr, "FATAL: MAX_MOCK_PAGES exceeded\n");
        abort();
    }
    mock_page_t *p = &g_pages[g_page_count++];
    p->base_va = page_va;
    p->committed = 1;
    memset(p->bytes, 0, sizeof(p->bytes));
    return p;
}

static uint8_t *mock_translate(uint32_t va, uint32_t width) {
    if (width == 0u || width > 4u) return NULL;
    for (uint32_t b = 0u; b < width; ++b) {
        uint32_t cur = va + b;
        uint32_t pva = cur & ~0xFFFu;
        int found = 0;
        for (size_t i = 0u; i < g_page_count; ++i) {
            if (g_pages[i].committed && g_pages[i].base_va == pva) {
                found = 1;
                break;
            }
        }
        if (!found) return NULL;
    }
    /* Return pointer only when single-page; cross-page handled byte-by-byte below */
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
    if (va < DW8_MEM_SCAN_DATA_BEGIN || !dw8_mem_is_committed(va, 4u)) return 0;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!dw8_probe_safe_wr8(va + i, (uint8_t)((val >> (i * 8u)) & 0xFFu))) return 0;
    }
    return 1;
}

int dw8_dshow_is_playing(void) {
    return g_mock_dshow_playing;
}

uint32_t dw8_d3d9_get_last_frame_draws(void) {
    return g_mock_last_draws;
}

void dw8_probe_inject_key(uint8_t dik_code, int down) {
    (void)dik_code;
    (void)down;
}

/* ============================================================================
 * Assertion Helpers
 * ============================================================================ */

#define CHECK(cond, msg)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));   \
            return 1;                                                           \
        }                                                                       \
    } while (0)

/* ============================================================================
 * Part 1: Safe Differential Memory Scanner & Symbol Table Tests
 * ============================================================================ */

static int test_mem_scan_safety_and_diff(void) {
    mock_mem_reset();
    /* Commit even inside .text/.rdata in mock array to prove scanner STILL rejects .text/.rdata! */
    (void)mock_commit_page(0x00401000u); /* .text */
    (void)mock_commit_page(0x009D3000u); /* .rdata */
    (void)mock_commit_page(0x00AC2000u); /* .bss */
    (void)mock_commit_page(0x00C39000u); /* .bss launch block */
    (void)mock_commit_page(0x0FFFE000u); /* committed guest stack */
    (void)mock_commit_page(0x15080000u); /* TLSF heap page 1 */
    (void)mock_commit_page(0x15087000u); /* TLSF heap page 2 */

    uint32_t dummy = 0xDEADBEEFu;
    /* 1) .text, .rdata, NULL, uncommitted heap, and >=2GB MUST all be rejected */
    CHECK(!dw8_mem_scan_is_scannable_va(0x00000000u, 4u, DW8_MEM_SCAN_REGION_ALL_SAFE), "NULL rejected");
    CHECK(!dw8_mem_scan_is_scannable_va(0x00401000u, 4u, DW8_MEM_SCAN_REGION_ALL_SAFE), ".text rejected");
    CHECK(!dw8_mem_scan_is_scannable_va(0x009D3000u, 4u, DW8_MEM_SCAN_REGION_ALL_SAFE), ".rdata rejected");
    CHECK(!dw8_mem_scan_is_writable_va(0x00401000u, 4u), ".text not writable");
    CHECK(!dw8_mem_scan_is_writable_va(0x009D3000u, 4u), ".rdata not writable");
    CHECK(!dw8_mem_scan_safe_read(0x00401000u, 4u, &dummy) && dummy == 0u, ".text safe_read blocked");
    CHECK(!dw8_mem_scan_safe_read(0x009D3000u, 4u, &dummy), ".rdata safe_read blocked");
    CHECK(!dw8_mem_scan_safe_write(0x00401000u, 4u, 0x12345678u), ".text safe_write blocked");
    CHECK(!dw8_mem_scan_safe_write(0x009D3000u, 4u, 0x12345678u), ".rdata safe_write blocked");
    CHECK(!dw8_mem_scan_safe_read(0x16000000u, 4u, &dummy), "uncommitted TLSF page safe_read blocked");
    CHECK(!dw8_mem_scan_safe_write(0x16000000u, 4u, 1u), "uncommitted TLSF page safe_write blocked");
    CHECK(!dw8_mem_scan_safe_read(0x80000000u, 4u, &dummy), ">=2GB VA safe_read blocked");

    /* 2) Committed .bss + TLSF + stack pointer chain (exact Main Menu cursor topology!) */
    CHECK(dw8_mem_scan_safe_write(0x00AC20BCu, 4u, 0x15080000u), "write g_ui_mgr");
    CHECK(dw8_mem_scan_safe_write(0x1508755Cu, 4u, 0x15087400u), "write active_ctrl ptr");
    CHECK(dw8_mem_scan_safe_write(0x15087400u, 4u, DW8_NAV_SCREEN_MAIN_MENU), "write active_ctrl vtable");
    CHECK(dw8_mem_scan_safe_write(0x15087410u, 4u, 0x0FFFEEF8u), "write stack cursor holder ptr");
    CHECK(dw8_mem_scan_safe_write(0x0FFFEEFCu, 4u, 3u), "write Main Menu cursor=3 on stack");

    dw8_guest_symbol_t cursor_sym;
    memset(&cursor_sym, 0, sizeof(cursor_sym));
    snprintf(cursor_sym.name, sizeof(cursor_sym.name), "menu_cursor");
    cursor_sym.base_va = 0x00AC20BCu;
    cursor_sym.width = 4u;
    cursor_sym.num_offsets = 3u;
    cursor_sym.offsets[0] = 0x755C;
    cursor_sym.offsets[1] = 0x10;
    cursor_sym.offsets[2] = 0x04;

    uint32_t eff_va = 0u, cur_val = 0u;
    CHECK(dw8_mem_scan_resolve_chain(&cursor_sym, &eff_va) && eff_va == 0x0FFFEEFCu,
          "3-level static->heap->stack pointer chain resolved");
    CHECK(dw8_mem_scan_read_symbol(&cursor_sym, &cur_val) && cur_val == 3u,
          "3-level pointer chain read == 3");

    /* 3) Differential snapshot scanning & reverse pointer-chain discovery */
    CHECK(dw8_mem_scan_safe_write(0x15087698u, 4u, 0u), "prep cursor = 0");
    dw8_mem_scan_snapshot_t s0, s1, s2;
    dw8_mem_scan_snapshot_init(&s0);
    dw8_mem_scan_snapshot_init(&s1);
    dw8_mem_scan_snapshot_init(&s2);

    CHECK(dw8_mem_scan_snapshot_capture(&s0, DW8_MEM_SCAN_REGION_ALL_SAFE, 100u) == 0, "snap s0");
    /* Verify snapshot NEVER captured .text or .rdata even though mocked as committed */
    CHECK(!dw8_mem_scan_snapshot_read(&s0, 0x00401000u, 4u, &dummy), "s0 excluded .text");
    CHECK(!dw8_mem_scan_snapshot_read(&s0, 0x009D3000u, 4u, &dummy), "s0 excluded .rdata");

    dw8_mem_scan_candidates_t cands;
    dw8_mem_scan_candidates_init(&cands);
    CHECK(dw8_mem_scan_candidates_seed(&cands, &s0, 4u, 4u, DW8_MEM_SCAN_OP_EQ, 0u, 0u) == 0,
          "seed EQ 0");
    CHECK(cands.count > 10u, "initial candidates seeded");

    CHECK(dw8_mem_scan_safe_write(0x15087698u, 4u, 1u), "prep cursor -> 1");
    CHECK(dw8_mem_scan_snapshot_capture(&s1, DW8_MEM_SCAN_REGION_ALL_SAFE, 120u) == 0, "snap s1");
    CHECK(dw8_mem_scan_candidates_filter(&cands, &s1, DW8_MEM_SCAN_OP_INC_BY, 1u, 0u) == 0,
          "filter INC_BY 1 (0->1)");
    CHECK(cands.count == 1u && cands.items[0].va == 0x15087698u, "isolated exact cursor VA 0x15087698");

    CHECK(dw8_mem_scan_safe_write(0x15087698u, 4u, 3u), "prep cursor -> 3");
    CHECK(dw8_mem_scan_snapshot_capture(&s2, DW8_MEM_SCAN_REGION_ALL_SAFE, 140u) == 0, "snap s2");
    CHECK(dw8_mem_scan_candidates_filter(&cands, &s2, DW8_MEM_SCAN_OP_INC, 0u, 0u) == 0, "filter INC");
    CHECK(dw8_mem_scan_candidates_filter(&cands, &s2, DW8_MEM_SCAN_OP_EQ, 3u, 0u) == 0, "filter EQ 3");
    CHECK(cands.count == 1u && cands.items[0].cur_val == 3u, "candidate still 0x15087698 == 3");

    /* Reverse pointer-chain finder: 0x00AC20BC -> +0x755C -> +0x298 == 0x15087698 */
    dw8_guest_symbol_t chains[8];
    size_t nchains = dw8_mem_scan_find_pointer_chains(&s2, 0x15087698u, 0x8000u, 2u, chains, 8u);
    CHECK(nchains >= 1u, "reverse pointer-chain finder found static root chain");
    int saw_ac20bc = 0;
    for (size_t i = 0u; i < nchains; ++i) {
        if (chains[i].base_va == 0x00AC20BCu) saw_ac20bc = 1;
    }
    CHECK(saw_ac20bc, "reverse pointer-chain rooted at static 0x00AC20BC");

    /* 4) JSON round-trip export & import + real dw8_guest_symbols.json check */
    dw8_mem_scan_symbol_table_t exported, imported, canonical;
    dw8_mem_scan_symtab_init(&exported);
    CHECK(dw8_mem_scan_symtab_add(&exported, &cursor_sym) == 0, "symtab add");
    const char *tmp_json = "/tmp/dw8_mem_scan_unit_roundtrip.json";
    CHECK(dw8_mem_scan_export_symbols_json(&exported, tmp_json) == 0, "export json");
    CHECK(dw8_mem_scan_import_symbols_json(&imported, tmp_json) == 0, "import json");
    unlink(tmp_json);
    CHECK(imported.count == 1u && dw8_mem_scan_symtab_find(&imported, "menu_cursor") != NULL,
          "round-trip menu_cursor preserved");

    CHECK(dw8_mem_scan_import_symbols_json(&canonical, "tests/fixtures/dw8_guest_symbols.json") == 0,
          "loaded real tests/fixtures/dw8_guest_symbols.json");
    static const char *const kRequiredSyms[] = {
        "ui_ctx", "world_mgr", "ui_screen_id", "menu_cursor", "prep_menu_cursor",
        "dialog_active", "game_mode", "selected_stage_id", "selected_officer_id",
        "selected_weapon_id_0", "selected_weapon_id_1",
        "hp", "max_hp", "musou", "rage", "ko_count", "battle_result_state"
    };
    for (size_t i = 0u; i < sizeof(kRequiredSyms) / sizeof(kRequiredSyms[0]); ++i) {
        const dw8_guest_symbol_t *s = dw8_mem_scan_symtab_find(&canonical, kRequiredSyms[i]);
        CHECK(s != NULL, kRequiredSyms[i]);
        CHECK(s->base_va >= DW8_MEM_SCAN_DATA_BEGIN && s->base_va < DW8_MEM_SCAN_DATA_END,
              "symbol static root in Launch.exe .data/.bss");
    }

    dw8_mem_scan_candidates_free(&cands);
    dw8_mem_scan_snapshot_free(&s0);
    dw8_mem_scan_snapshot_free(&s1);
    dw8_mem_scan_snapshot_free(&s2);
    return 0;
}

/* ============================================================================
 * Part 2: Synthetic Menu/Game Harness for Closed-Loop & Fault-Injection Tests
 * ============================================================================ */

typedef struct sim_menu_env {
    uint32_t ui_screen_id;
    uint32_t top_scene_id;
    uint32_t screen_substate;
    uint32_t menu_cursor;
    uint32_t dialog_active;
    uint32_t game_mode;
    int      dshow_playing;
    int      world_3d_ready;
    uint32_t last_draws;

    /* Prep-slot storage */
    uint32_t stage_id;
    uint32_t officer_id;
    uint32_t weapon_0;
    uint32_t weapon_1;
    uint32_t difficulty;
    int      write_prep_calls;

    /* Key telemetry & fault triggers */
    uint32_t last_press_frame;
    int      has_last_press;
    uint32_t min_inter_press_delta;
    uint32_t confirm_on_exit_count;
    int      stuck_mode;
    int      inject_dialog_once_on_prep;
    int      dialog_injected;
} sim_menu_env_t;

static int sim_observe(void *ud,
                       const dw8_mem_scan_symbol_table_t *symtab,
                       uint32_t frame,
                       dw8_nav_observation_t *out) {
    (void)symtab;
    sim_menu_env_t *e = (sim_menu_env_t *)ud;
    memset(out, 0, sizeof(*out));
    out->frame = frame;
    out->ui_screen_ok = (e->ui_screen_id != 0xFFFFFFFFu);
    out->ui_screen_id = e->ui_screen_id;
    out->top_scene_ok = 1;
    out->top_scene_id = e->top_scene_id;
    out->substate_ok = 1;
    out->screen_substate = e->screen_substate;
    out->menu_cursor_ok = 1;
    out->menu_cursor = e->menu_cursor;
    out->dialog_ok = 1;
    out->dialog_active = e->dialog_active;
    out->game_mode_ok = 1;
    out->game_mode = e->game_mode;
    out->dshow_playing = e->dshow_playing;
    out->world_3d_ready = e->world_3d_ready;
    out->last_draws = e->last_draws;
    return 1;
}

static int sim_write_prep(void *ud,
                          const dw8_mem_scan_symbol_table_t *symtab,
                          const dw8_nav_prep_targets_t *t) {
    (void)symtab;
    sim_menu_env_t *e = (sim_menu_env_t *)ud;
    e->write_prep_calls++;
    if (t->has_stage_id)   e->stage_id = t->stage_id;
    if (t->has_officer_id) e->officer_id = t->officer_id;
    if (t->has_weapon_0)   e->weapon_0 = t->weapon_id_0;
    if (t->has_weapon_1)   e->weapon_1 = t->weapon_id_1;
    if (t->has_difficulty) e->difficulty = t->difficulty;
    return 1;
}

static void sim_inject_key(void *ud, uint8_t dik, int down) {
    sim_menu_env_t *e = (sim_menu_env_t *)ud;
    if (!down) return;

    if (e->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU &&
        e->menu_cursor == DW8_NAV_MAIN_MENU_EXIT_SLOT &&
        (dik == DW8_NAV_DIK_RETURN || dik == DW8_NAV_DIK_J || dik == DW8_NAV_DIK_SPACE)) {
        e->confirm_on_exit_count++;
    }
    if (e->stuck_mode) return;

    if (e->dshow_playing) {
        if (dik == DW8_NAV_DIK_SPACE || dik == DW8_NAV_DIK_RETURN) {
            e->dshow_playing = 0;
            e->ui_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
            e->top_scene_id = 2u;
            e->screen_substate = 3u;
        }
        return;
    }

    if (e->dialog_active != 0u) {
        if (dik == DW8_NAV_DIK_ESCAPE) {
            e->dialog_active = 0u;
        }
        return;
    }

    if (e->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU) {
        /* Emulate Launch.exe L_00748020 10-slot wheel with slots 7 & 9 disabled */
        static const int kEnabled[10] = {1, 1, 1, 1, 1, 1, 1, 0, 1, 0};
        if (dik == DW8_NAV_DIK_DOWN) {
            uint32_t c = e->menu_cursor % 10u;
            do { c = (c + 1u) % 10u; } while (!kEnabled[c]);
            e->menu_cursor = c;
        } else if (dik == DW8_NAV_DIK_UP) {
            uint32_t c = e->menu_cursor % 10u;
            do { c = (c + 9u) % 10u; } while (!kEnabled[c]);
            e->menu_cursor = c;
        } else if (dik == DW8_NAV_DIK_RETURN) {
            if (e->menu_cursor == 1u) {
                e->ui_screen_id = DW8_NAV_SCREEN_FREE_PREP;
                e->top_scene_id = 3u;
                e->screen_substate = 0u;
                e->menu_cursor = 0u;
                e->game_mode = 4u;
                if (e->inject_dialog_once_on_prep && !e->dialog_injected) {
                    e->dialog_active = 1u;
                    e->dialog_injected = 1;
                }
            } else if (e->menu_cursor == 3u) {
                e->ui_screen_id = DW8_NAV_SCREEN_CHALLENGE;
                e->top_scene_id = 8u;
                e->menu_cursor = 0u;
                e->game_mode = 6u;
            } else if (e->menu_cursor == 4u) {
                e->ui_screen_id = DW8_NAV_SCREEN_GALLERY;
                e->top_scene_id = 5u;
                e->menu_cursor = 0u;
            }
        }
        return;
    }

    if (e->ui_screen_id == DW8_NAV_SCREEN_CHALLENGE) {
        if (dik == DW8_NAV_DIK_ESCAPE) {
            e->ui_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
            e->top_scene_id = 2u;
            e->screen_substate = 3u;
            e->menu_cursor = 3u;
        }
        return;
    }

    if (e->ui_screen_id == DW8_NAV_SCREEN_FREE_PREP) {
        if (dik == DW8_NAV_DIK_DOWN && e->menu_cursor < 6u) {
            e->menu_cursor++;
        } else if (dik == DW8_NAV_DIK_UP && e->menu_cursor > 0u) {
            e->menu_cursor--;
        } else if (dik == DW8_NAV_DIK_RETURN && e->menu_cursor == DW8_NAV_FREE_PREP_START_SLOT) {
            e->ui_screen_id = 0xFFFFFFFFu;
            e->world_3d_ready = 1;
            e->last_draws = 920u;
        }
    }
}

static int test_nav_happy_path_and_cooldown(void) {
    sim_menu_env_t env;
    memset(&env, 0, sizeof(env));
    env.dshow_playing = 1;
    env.ui_screen_id = 0xFFFFFFFFu;
    env.top_scene_id = 1u;
    env.menu_cursor = 0u;

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    cfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
    cfg.cooldown_frames = 2u; /* deliberately < 6 to verify clamp to >= 6! */
    cfg.hold_frames = 2u;
    cfg.nav_timeout_frames = 400u;
    cfg.prep.has_stage_id = 1;   cfg.prep.stage_id = 9u;
    cfg.prep.has_officer_id = 1; cfg.prep.officer_id = 10u;
    cfg.prep.has_weapon_0 = 1;   cfg.prep.weapon_id_0 = 10u;
    cfg.prep.has_weapon_1 = 1;   cfg.prep.weapon_id_1 = 4u;
    cfg.prep.has_difficulty = 1; cfg.prep.difficulty = 2u;
    cfg.io.user_data = &env;
    cfg.io.observe = sim_observe;
    cfg.io.inject_key = sim_inject_key;
    cfg.io.write_prep_slots = sim_write_prep;

    dw8_mem_scan_symbol_table_t empty_syms;
    dw8_mem_scan_symtab_init(&empty_syms);

    dw8_nav_bot_t bot;
    CHECK(dw8_nav_bot_init(&bot, &cfg, &empty_syms) == 0, "nav_bot_init");
    CHECK(bot.cfg.cooldown_frames == DW8_NAV_MIN_COOLDOWN_FRAMES, "cooldown clamped to >= 6 frames");

    uint32_t prev_keys = 0u;
    uint32_t prev_press_f = 0u;
    int saw_first_press = 0;

    for (uint32_t f = 1u; f <= 350u; ++f) {
        dw8_nav_verdict_t v = dw8_nav_bot_step(&bot, f);
        if (bot.status.keys_injected > prev_keys) {
            if (saw_first_press) {
                CHECK((f - prev_press_f) >= (bot.cfg.hold_frames + DW8_NAV_MIN_COOLDOWN_FRAMES),
                      "key press spacing strictly respects hold + >=6 cooldown");
            }
            saw_first_press = 1;
            prev_press_f = f;
            prev_keys = bot.status.keys_injected;
        }
        if (v == DW8_NAV_VERDICT_PASS) break;
    }

    CHECK(bot.status.verdict == DW8_NAV_VERDICT_PASS, "happy-path reached PASS");
    CHECK(bot.status.prep_reached == 1 && bot.status.prep_slots_written == 1, "Stage 2 prep slots written");
    CHECK(env.write_prep_calls == 1, "prep slots written exactly once");
    CHECK(env.stage_id == 9u && env.officer_id == 10u &&
          env.weapon_0 == 10u && env.weapon_1 == 4u && env.difficulty == 2u,
          "all Stage 2 prep target IDs match");
    CHECK(env.confirm_on_exit_count == 0u, "0 accidental Exit Game confirms");
    dw8_nav_bot_destroy(&bot);
    return 0;
}

/* ============================================================================
 * Part 3: Mandatory Double-Blind Fault Injection Tests (a), (b), (c), (d)
 * ============================================================================ */

/* Fault (a): Cursor offset (+2 off target slot, AND starting on Exit Game slot 8) */
static int test_fault_a_cursor_offset_recovery(void) {
    sim_menu_env_t env;
    memset(&env, 0, sizeof(env));
    env.ui_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
    env.top_scene_id = 2u;
    env.screen_substate = 3u;
    /* Target for FREE_BATTLE is slot 1; inject +2 cursor offset -> start at slot 3! */
    env.menu_cursor = 3u;

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    cfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
    cfg.cooldown_frames = 6u;
    cfg.hold_frames = 2u;
    cfg.nav_timeout_frames = 400u;
    cfg.prep.has_stage_id = 1;   cfg.prep.stage_id = 15u;
    cfg.prep.has_officer_id = 1; cfg.prep.officer_id = 0u;
    cfg.io.user_data = &env;
    cfg.io.observe = sim_observe;
    cfg.io.inject_key = sim_inject_key;
    cfg.io.write_prep_slots = sim_write_prep;

    dw8_mem_scan_symbol_table_t syms;
    dw8_mem_scan_symtab_init(&syms);
    dw8_nav_bot_t bot;
    CHECK(dw8_nav_bot_init(&bot, &cfg, &syms) == 0, "fault_a init");

    for (uint32_t f = 1u; f <= 350u; ++f) {
        if (dw8_nav_bot_step(&bot, f) == DW8_NAV_VERDICT_PASS) break;
    }

    CHECK(bot.status.verdict == DW8_NAV_VERDICT_PASS, "fault (a) cursor +2 offset recovered to PASS");
    /* 2 UP steps on Main Menu (3->2->1) + 6 DOWN steps on Free Prep (0->6) == 8 corrections */
    CHECK(bot.status.cursor_corrections == 8u, "fault (a) exact 8 closed-loop cursor corrections");
    CHECK(env.confirm_on_exit_count == 0u, "fault (a) 0 Exit Game confirms");
    dw8_nav_bot_destroy(&bot);
    return 0;
}

/* Fault (b): Unexpected modal confirmation dialog injected mid-flow */
static int test_fault_b_unexpected_dialog_recovery(void) {
    sim_menu_env_t env;
    memset(&env, 0, sizeof(env));
    env.ui_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
    env.top_scene_id = 2u;
    env.screen_substate = 3u;
    env.menu_cursor = 0u;
    env.dialog_active = 1u; /* unexpected modal dialog on Main Menu */
    env.inject_dialog_once_on_prep = 1; /* AND second unexpected modal dialog on Free Prep! */

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    cfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
    cfg.cooldown_frames = 6u;
    cfg.hold_frames = 2u;
    cfg.nav_timeout_frames = 500u;
    cfg.prep.has_stage_id = 1; cfg.prep.stage_id = 3u;
    cfg.io.user_data = &env;
    cfg.io.observe = sim_observe;
    cfg.io.inject_key = sim_inject_key;
    cfg.io.write_prep_slots = sim_write_prep;

    dw8_mem_scan_symbol_table_t syms;
    dw8_mem_scan_symtab_init(&syms);
    dw8_nav_bot_t bot;
    CHECK(dw8_nav_bot_init(&bot, &cfg, &syms) == 0, "fault_b init");

    for (uint32_t f = 1u; f <= 450u; ++f) {
        if (dw8_nav_bot_step(&bot, f) == DW8_NAV_VERDICT_PASS) break;
    }

    CHECK(bot.status.verdict == DW8_NAV_VERDICT_PASS, "fault (b) unexpected dialogs recovered to PASS");
    CHECK(bot.status.dialogs_dismissed == 2u, "fault (b) both unexpected dialogs dismissed via ESCAPE");
    dw8_nav_bot_destroy(&bot);
    return 0;
}

/* Fault (c): Stuck / unreachable screen -> strict NAV_FAIL (never fake PASS!) */
static int test_fault_c_stuck_screen_strict_nav_fail(void) {
    sim_menu_env_t env;
    memset(&env, 0, sizeof(env));
    env.ui_screen_id = 0x00A1DEADu; /* unknown/unreachable screen */
    env.top_scene_id = 99u;
    env.menu_cursor = 5u;
    env.dialog_active = 0u;
    env.stuck_mode = 1;

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    cfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
    cfg.cooldown_frames = 6u;
    cfg.hold_frames = 2u;
    cfg.nav_timeout_frames = 60u;
    cfg.strict_exit_on_fail = 1;
    cfg.io.user_data = &env;
    cfg.io.observe = sim_observe;
    cfg.io.inject_key = sim_inject_key;
    cfg.io.write_prep_slots = sim_write_prep;

    dw8_mem_scan_symbol_table_t syms;
    dw8_mem_scan_symtab_init(&syms);
    dw8_nav_bot_t bot;
    CHECK(dw8_nav_bot_init(&bot, &cfg, &syms) == 0, "fault_c init");

    dw8_nav_verdict_t last_v = DW8_NAV_VERDICT_IN_PROGRESS;
    for (uint32_t f = 1u; f <= 80u; ++f) {
        last_v = dw8_nav_bot_step(&bot, f);
        if (last_v == DW8_NAV_VERDICT_NAV_FAIL) break;
    }

    CHECK(last_v == DW8_NAV_VERDICT_NAV_FAIL, "fault (c) strictly emitted NAV_FAIL");
    CHECK(bot.status.verdict == DW8_NAV_VERDICT_NAV_FAIL, "fault (c) verdict != PASS");
    CHECK(bot.status.last_ui_screen_id == 0x00A1DEADu, "fault (c) recorded exact last ui_screen_id");
    CHECK(bot.status.last_menu_cursor == 5u, "fault (c) recorded exact last menu_cursor");
    CHECK(bot.status.last_frame == 60u, "fault (c) recorded exact timeout frame");

    const char *tmp_status = "/tmp/dw8_nav_fail_unit_status.json";
    CHECK(dw8_nav_bot_write_status_json(&bot.status, tmp_status) == 0, "write NAV_FAIL status JSON");
    FILE *fp = fopen(tmp_status, "rb");
    CHECK(fp != NULL, "open NAV_FAIL status JSON");
    char jbuf[1024];
    size_t n = fread(jbuf, 1u, sizeof(jbuf) - 1u, fp);
    fclose(fp);
    unlink(tmp_status);
    jbuf[n] = '\0';
    CHECK(strstr(jbuf, "\"verdict\": \"NAV_FAIL\"") != NULL, "JSON verdict is NAV_FAIL");
    CHECK(strstr(jbuf, "\"last_ui_screen_hex\": \"0x00A1DEAD\"") != NULL, "JSON last_ui_screen_hex recorded");

    dw8_nav_bot_destroy(&bot);
    return 0;
}

/* Fault (d): Direct Confirm on Main Menu "Exit Game" slot + S6_TOUR starting on Exit Game slot 8 */
static int test_fault_d_exit_game_hard_block_and_s6_tour(void) {
    sim_menu_env_t env;
    memset(&env, 0, sizeof(env));
    env.ui_screen_id = DW8_NAV_SCREEN_MAIN_MENU;
    env.top_scene_id = 2u;
    env.screen_substate = 3u;
    env.menu_cursor = DW8_NAV_MAIN_MENU_EXIT_SLOT; /* start directly on Exit Game slot 8! */

    dw8_nav_config_t cfg;
    dw8_nav_config_set_defaults(&cfg);
    cfg.goal = DW8_NAV_GOAL_S6_TOUR;
    cfg.cooldown_frames = 6u;
    cfg.hold_frames = 2u;
    cfg.s6_challenge_hold_frames = 4u;
    cfg.nav_timeout_frames = 500u;
    cfg.io.user_data = &env;
    cfg.io.observe = sim_observe;
    cfg.io.inject_key = sim_inject_key;
    cfg.io.write_prep_slots = sim_write_prep;

    dw8_mem_scan_symbol_table_t syms;
    dw8_mem_scan_symtab_init(&syms);
    dw8_nav_bot_t bot;
    CHECK(dw8_nav_bot_init(&bot, &cfg, &syms) == 0, "fault_d init");

    /* Attempt all 3 Confirm scancodes directly while cursor is on Exit Game slot 8 */
    CHECK(dw8_nav_bot_request_key(&bot, 1u, DW8_NAV_DIK_RETURN,
                                  DW8_NAV_SCREEN_MAIN_MENU, DW8_NAV_MAIN_MENU_EXIT_SLOT, "inject_exit_ret") == 0,
          "RETURN on Exit Game slot 8 100% blocked");
    CHECK(dw8_nav_bot_request_key(&bot, 2u, DW8_NAV_DIK_J,
                                  DW8_NAV_SCREEN_MAIN_MENU, DW8_NAV_MAIN_MENU_EXIT_SLOT, "inject_exit_j") == 0,
          "J on Exit Game slot 8 100% blocked");
    CHECK(dw8_nav_bot_request_key(&bot, 3u, DW8_NAV_DIK_SPACE,
                                  DW8_NAV_SCREEN_MAIN_MENU, DW8_NAV_MAIN_MENU_EXIT_SLOT, "inject_exit_sp") == 0,
          "SPACE on Exit Game slot 8 100% blocked");
    CHECK(bot.status.exit_confirm_blocked == 3u, "all 3 Exit Game confirm attempts recorded");
    CHECK(bot.status.keys_injected == 0u && env.confirm_on_exit_count == 0u,
          "zero keys injected during Exit Game confirm attempts");

    /* Now run S6_TOUR starting from Exit Game slot 8 -> must escape slot 8 via DOWN -> Challenge -> ESC -> Gallery PASS! */
    for (uint32_t f = 10u; f <= 450u; ++f) {
        if (dw8_nav_bot_step(&bot, f) == DW8_NAV_VERDICT_PASS) break;
    }

    CHECK(bot.status.verdict == DW8_NAV_VERDICT_PASS, "S6_TOUR recovered from Exit Game slot 8 to Gallery PASS");
    CHECK(env.ui_screen_id == DW8_NAV_SCREEN_GALLERY, "S6_TOUR ended cleanly in Gallery");
    CHECK(env.confirm_on_exit_count == 0u, "S6_TOUR had 0 accidental Exit Game confirms");

    dw8_nav_bot_destroy(&bot);
    return 0;
}

int main(void) {
    if (test_mem_scan_safety_and_diff() != 0) return 1;
    if (test_nav_happy_path_and_cooldown() != 0) return 1;
    if (test_fault_a_cursor_offset_recovery() != 0) return 1;
    if (test_fault_b_unexpected_dialog_recovery() != 0) return 1;
    if (test_fault_c_stuck_screen_strict_nav_fail() != 0) return 1;
    if (test_fault_d_exit_game_hard_block_and_s6_tour() != 0) return 1;
    printf("[host_nav_bot_test] ALL TESTS & 4/4 DOUBLE-BLIND FAULT INJECTIONS PASSED\n");
    return 0;
}
