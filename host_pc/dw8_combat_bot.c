/*
 * host_pc/dw8_combat_bot.c
 *
 * Phase C M3.8 (WP-C7 / P0-06b §8.5 / P1-19 / RT-C08 / RT-C09):
 * Autonomous deterministic Combat Bot, full DW8 moveset scheduler,
 * post-victory Battle Results -> Free Mode Prep multi-battle loop controller,
 * skeleton NaN/Inf & audio true-peak (dBTP) monitors, and single-process
 * 10-battle RSS soak JSONL / `[RSS_SOAK]` telemetry writer.
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds and runtime
 * archives; active ONLY when compiled with -DDW8_TEST_AUTOMATION=1.
 * Every exported symbol uses the mandatory `dw8_combat_` prefix.
 */
#define _GNU_SOURCE
#define DW8_COMBAT_BOT_IMPLEMENTATION 1

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include "dw8_combat_bot.h"
#include "../runtime/core/mem.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__linux__)
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif

/* Optional weak runtime hooks (allows standalone unit tests without full host link) */
__attribute__((weak)) extern int      dw8_dshow_is_playing(void);
__attribute__((weak)) extern uint32_t dw8_d3d9_get_last_frame_draws(void);
__attribute__((weak)) extern void     dw8_d3d9_set_max_frames(uint32_t max_frames);
__attribute__((weak)) extern int      dw8_probe_safe_rd32(uint32_t va, uint32_t *out);
__attribute__((weak)) extern void     dw8_probe_inject_key(uint8_t dik_code, int down);
__attribute__((weak)) extern void     dw8_input_inject_axis(int axis_idx, int16_t value);
__attribute__((weak)) extern void     dw8_heap_get_stats(dw8_heap_stats_t *out);
__attribute__((weak)) extern void     dw8_mem_get_gov_stats(dw8_mem_gov_stats_t *out);
__attribute__((weak)) extern void     dw8_mem_on_level_transition(void);
__attribute__((weak)) extern void     dw8_level_watch_wait_reclaim_idle(void);
__attribute__((weak)) extern void     dw8_combat_vk_drain_deferred_for_soak(void);
__attribute__((weak)) extern void     dw8_combat_vk_request_post_present_drain(uint32_t frames);
__attribute__((weak)) extern void     dw8_combat_vk_enable_soak_mmap_shadows(int enable);
__attribute__((weak)) extern void     dw8_combat_vk_log_soak_diag(uint32_t battle_idx);

#define DW8_COMBAT_WORLD_MGR_VA           0x00AAEEF4u
#define DW8_COMBAT_COL_MGR_OFF            0x08u
#define DW8_COMBAT_BATTLE_UNIT_MGR_VA     0x00AAEDC8u
#define DW8_COMBAT_PLAYER_CTRL_VA         0x00AAEDCCu
#define DW8_COMBAT_BATTLE_FLOW_VA         0x00AAEDD8u
#define DW8_COMBAT_BATTLE_RESULT_STATE_VA 0x00ABB7B0u
#define DW8_COMBAT_DEFAULT_SYMBOLS_PATH   "tests/fixtures/dw8_guest_symbols.json"

/* Local fallback skeleton NaN counter when d3d9_shim.c is not linked in standalone test */
static uint64_t g_local_skeleton_nan_total = 0ULL;

/* Diverse 10-battle Free Mode rotation covering all factions, weather/water/fire/snow/crowd
 * stages, and both base (0..76) and XL (77..81) playable officers & EX weapons. */
static const dw8_combat_roster_entry_t k_default_soak_roster[10] = {
    {  12u,  4u,  4u, 22u, 2u }, /* 1: Tong Gate Snow (warmup 1 snow/ice)    - Cao Cao    (General Sword + Dual Blade) */
    {  13u,  3u,  3u, 77u, 2u }, /* 2: Hefei (warmup 2 peak 3637 draws)      - Zhang Liao (Twin Axes + XL War Trident) */
    {   9u, 10u, 10u, 11u, 2u }, /* 3: Chibi Fire/Ship                       - Zhao Yun   (Dragon Spear + Crescent Blade) */
    {   6u,  5u,  5u,  6u, 2u }, /* 4: Guandu                                - Zhou Yu    (Staff + Swallow Swords) */
    {   1u, 16u, 16u, 15u, 2u }, /* 5: Hulao Gate 1000                       - Lu Bu      (Halberd + Chain Whip) */
    {   0u,  0u,  0u,  3u, 2u }, /* 6: Luoyang Escape                        - Xiahou Dun (Podao + Twin Axes) */
    {  11u, 11u, 11u, 12u, 2u }, /* 7: Xiapi Flood                           - Guan Yu    (Crescent Blade + Double Pike) */
    {  14u, 13u, 13u,  2u, 2u }, /* 8: Mt. Dingjun                           - Zhuge Liang(War Fan + Horsehair Whip) */
    {   5u, 77u, 77u,  1u, 2u }, /* 9: Wancheng                              - Yu Jin XL  (XL War Trident + Hand Axe) */
    { 360u, 81u, 81u, 16u, 2u }  /* 10: XL Stage 360                         - Lu Lingqi  (XL Crossed Pike + Halberd) */
};

/* ============================================================================
 * 1. String, Roster, Skeleton NaN & Linux `/proc/self/status` Helpers
 * ============================================================================ */

const char *dw8_combat_phase_name(dw8_combat_phase_t phase) {
    switch (phase) {
        case DW8_COMBAT_PHASE_IDLE:            return "IDLE";
        case DW8_COMBAT_PHASE_WAIT_BATTLE:     return "WAIT_BATTLE";
        case DW8_COMBAT_PHASE_ACTIVE_COMBAT:   return "ACTIVE_COMBAT";
        case DW8_COMBAT_PHASE_TRIGGER_VICTORY: return "TRIGGER_VICTORY";
        case DW8_COMBAT_PHASE_RESULTS_RETURN:  return "RESULTS_RETURN";
        case DW8_COMBAT_PHASE_DONE:            return "DONE";
        case DW8_COMBAT_PHASE_NAV_FAIL:        return "NAV_FAIL";
        default:                               return "UNKNOWN";
    }
}

const char *dw8_combat_verdict_name(dw8_combat_verdict_t v) {
    switch (v) {
        case DW8_COMBAT_VERDICT_IDLE:        return "IDLE";
        case DW8_COMBAT_VERDICT_IN_PROGRESS: return "IN_PROGRESS";
        case DW8_COMBAT_VERDICT_PASS:        return "PASS";
        case DW8_COMBAT_VERDICT_NAV_FAIL:    return "NAV_FAIL";
        default:                             return "UNKNOWN";
    }
}

void dw8_combat_get_roster_entry(uint32_t battle_idx_1based,
                                 dw8_combat_roster_entry_t *out_entry) {
    if (!out_entry) return;
    if (battle_idx_1based == 0u) battle_idx_1based = 1u;
    uint32_t idx0 = battle_idx_1based - 1u;
    if (idx0 < 10u) {
        *out_entry = k_default_soak_roster[idx0];
        return;
    }
    uint32_t stg = (idx0 * 7u + 2u) % 230u;
    uint32_t off = (idx0 * 11u + 1u) % 82u;
    uint32_t w1  = (off + 17u) % 82u;
    out_entry->stage_id    = stg;
    out_entry->officer_id  = off;
    out_entry->weapon_id_0 = off;
    out_entry->weapon_id_1 = w1;
    out_entry->difficulty  = 2u;
}

uint64_t dw8_combat_scan_bone_floats(const float *floats, size_t float_count) {
    if (dw8_combat_d3d9_scan_vs_floats) {
        return dw8_combat_d3d9_scan_vs_floats(floats, float_count);
    }
    if (!floats || float_count == 0u) return 0ULL;
    uint64_t bad = 0ULL;
    for (size_t i = 0u; i < float_count; ++i) {
        uint32_t bits = 0u;
        memcpy(&bits, &floats[i], sizeof(bits));
        if ((bits & 0x7F800000u) == 0x7F800000u) {
            bad++;
        }
    }
    if (bad > 0ULL) {
        __atomic_fetch_add(&g_local_skeleton_nan_total, bad, __ATOMIC_RELAXED);
    }
    return bad;
}

uint64_t dw8_combat_get_skeleton_nan_total(void) {
    if (dw8_combat_d3d9_get_skeleton_nan_count) {
        return dw8_combat_d3d9_get_skeleton_nan_count();
    }
    return __atomic_load_n(&g_local_skeleton_nan_total, __ATOMIC_RELAXED);
}

void dw8_combat_reset_skeleton_nan_total(void) {
    if (dw8_combat_d3d9_get_and_reset_skeleton_nan_count) {
        (void)dw8_combat_d3d9_get_and_reset_skeleton_nan_count();
    }
    __atomic_store_n(&g_local_skeleton_nan_total, 0ULL, __ATOMIC_RELAXED);
}

int dw8_combat_read_proc_rss_mib(double *out_rss_mib, double *out_vhwm_mib) {
    double rss = -1.0;
    double hwm = -1.0;
    FILE *fp = fopen("/proc/self/status", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "VmRSS:", 6) == 0) {
                unsigned long kb = strtoul(line + 6, NULL, 10);
                rss = (double)kb / 1024.0;
            } else if (strncmp(line, "VmHWM:", 6) == 0) {
                unsigned long kb = strtoul(line + 6, NULL, 10);
                hwm = (double)kb / 1024.0;
            }
        }
        fclose(fp);
    }
    if (hwm < 0.0) {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            hwm = (double)ru.ru_maxrss / 1024.0;
        }
    }
    if (rss < 0.0 && hwm >= 0.0) rss = hwm;
    if (hwm < rss) hwm = rss;
    if (rss < 0.0) return -1;
    if (out_rss_mib)  *out_rss_mib  = rss;
    if (out_vhwm_mib) *out_vhwm_mib = hwm;
    return 0;
}

#if defined(__linux__)
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#ifndef PR_SET_THP_DISABLE
#define PR_SET_THP_DISABLE 41
#endif
#if defined(__SANITIZE_ADDRESS__)
#define DW8_COMBAT_ASAN_ACTIVE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DW8_COMBAT_ASAN_ACTIVE 1
#endif
#endif

static int dw8_combat_prefault_phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    int include_main_bss = data ? *(const int *)data : 0;
    int is_main_exe = (!info->dlpi_name || info->dlpi_name[0] == '\0') ? 1 : 0;

    for (uint32_t i = 0u; i < (uint32_t)info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || (ph->p_flags & PF_R) == 0u || ph->p_memsz == 0u) {
            continue;
        }
        uintptr_t seg_start = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        if (ph->p_filesz > 0u) {
            uintptr_t r_beg = seg_start & ~(uintptr_t)4095u;
            uintptr_t r_end = (seg_start + (uintptr_t)ph->p_filesz + 4095u) & ~(uintptr_t)4095u;
            if (r_end > r_beg) {
                int mrc = madvise((void *)r_beg, (size_t)(r_end - r_beg), MADV_POPULATE_READ);
#ifndef DW8_COMBAT_ASAN_ACTIVE
                if (mrc != 0 && (ph->p_flags & PF_W) == 0u) {
                    const volatile uint8_t *rp = (const volatile uint8_t *)r_beg;
                    size_t r_len = (size_t)(r_end - r_beg);
                    uint8_t acc = 0u;
                    for (size_t off = 0u; off < r_len; off += 4096u) {
                        acc ^= rp[off];
                    }
                    (void)acc;
                }
#else
                (void)mrc;
#endif
            }
        }
        if (is_main_exe && include_main_bss && (ph->p_flags & PF_W) != 0u &&
            ph->p_memsz > ph->p_filesz) {
            uintptr_t w_beg = (seg_start + (uintptr_t)ph->p_filesz) & ~(uintptr_t)4095u;
            uintptr_t w_end = (seg_start + (uintptr_t)ph->p_memsz + 4095u) & ~(uintptr_t)4095u;
            if (w_end > w_beg) {
                int wrc = madvise((void *)w_beg, (size_t)(w_end - w_beg), MADV_POPULATE_WRITE);
#ifndef DW8_COMBAT_ASAN_ACTIVE
                if (wrc != 0) {
                    size_t w_len = (size_t)(w_end - w_beg);
                    for (size_t off = 0u; off < w_len; off += 4096u) {
                        (void)__atomic_fetch_or((uint8_t *)(w_beg + off), 0u, __ATOMIC_RELAXED);
                    }
                }
#else
                (void)wrc;
#endif
            }
        }
    }
    return 0;
}

/* Prefault fixed compile-time ELF .text/.rodata (& main exe .bss) pages during warmup so
 * demand-paging 52.8 MiB of lifted officer/stage functions & dlopen'd Vulkan/D3D12 DSOs
 * across diverse stages does not masquerade as dynamic heap growth in VmRSS. */
static void dw8_combat_prefault_static_elf_pages(int include_main_bss) {
    (void)dl_iterate_phdr(dw8_combat_prefault_phdr_cb, &include_main_bss);
}

static void dw8_combat_read_rss_breakdown_mib(double *out_anon,
                                              double *out_file,
                                              double *out_shmem) {
    double anon = 0.0, file = 0.0, shmem = 0.0;
    FILE *fp = fopen("/proc/self/status", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "RssAnon:", 8) == 0) {
                anon = (double)strtoul(line + 8, NULL, 10) / 1024.0;
            } else if (strncmp(line, "RssFile:", 8) == 0) {
                file = (double)strtoul(line + 8, NULL, 10) / 1024.0;
            } else if (strncmp(line, "RssShmem:", 9) == 0) {
                shmem = (double)strtoul(line + 9, NULL, 10) / 1024.0;
            }
        }
        fclose(fp);
    }
    if (out_anon)  *out_anon  = anon;
    if (out_file)  *out_file  = file;
    if (out_shmem) *out_shmem = shmem;
}
#else
static void dw8_combat_prefault_static_elf_pages(int include_main_bss) {
    (void)include_main_bss;
}
static void dw8_combat_read_rss_breakdown_mib(double *out_anon,
                                              double *out_file,
                                              double *out_shmem) {
    if (out_anon)  *out_anon  = 0.0;
    if (out_file)  *out_file  = 0.0;
    if (out_shmem) *out_shmem = 0.0;
}
#endif

int dw8_combat_format_soak_jsonl_line(const dw8_combat_soak_record_t *rec,
                                      char *out_buf,
                                      size_t out_cap) {
    if (!rec || !out_buf || out_cap == 0u) return -EINVAL;
    double rss = isfinite(rec->rss_mib) ? rec->rss_mib : 0.0;
    double hwm = isfinite(rec->vhwm_mib) ? rec->vhwm_mib : rss;
    double tp  = isfinite(rec->audio_true_peak_dbtp) ? rec->audio_true_peak_dbtp : -120.0;
    int n = snprintf(
        out_buf, out_cap,
        "{\"battle_idx\":%u,\"stage_id\":%u,\"officer_id\":%u,"
        "\"weapon_id_0\":%u,\"weapon_id_1\":%u,"
        "\"rss_mib\":%.3f,\"vhwm_mib\":%.3f,"
        "\"madv_dontneed_calls\":%llu,\"madv_dontneed_bytes\":%llu,"
        "\"skeleton_nan_count\":%llu,"
        "\"audio_true_peak_dbtp\":%.3f,\"audio_clipped_samples\":%llu,"
        "\"peak_draws\":%u,\"ko_count\":%u,\"combat_frames\":%u,"
        "\"moves_executed\":%u,\"moves_executed_hex\":\"0x%06X\","
        "\"transition_frame\":%u}\n",
        rec->battle_idx,
        rec->stage_id,
        rec->officer_id,
        rec->weapon_id_0,
        rec->weapon_id_1,
        rss,
        hwm,
        (unsigned long long)rec->madv_dontneed_calls,
        (unsigned long long)rec->madv_dontneed_bytes,
        (unsigned long long)rec->skeleton_nan_count,
        tp,
        (unsigned long long)rec->audio_clipped_samples,
        rec->peak_draws,
        rec->ko_count,
        rec->combat_frames,
        rec->moves_executed,
        rec->moves_executed,
        rec->transition_frame);
    if (n < 0 || (size_t)n >= out_cap) return -ENOSPC;
    return n;
}

int dw8_combat_append_soak_jsonl(const char *jsonl_path,
                                 const dw8_combat_soak_record_t *rec,
                                 int truncate_first) {
    if (!jsonl_path || !jsonl_path[0] || !rec) return -EINVAL;
    char line[1024];
    int len = dw8_combat_format_soak_jsonl_line(rec, line, sizeof(line));
    if (len < 0) return len;

    FILE *fp = fopen(jsonl_path, truncate_first ? "wb" : "ab");
    if (!fp) return -errno;
    size_t wr = fwrite(line, 1u, (size_t)len, fp);
    int ferr = fflush(fp);
    int cerr = fclose(fp);
    if (wr != (size_t)len || ferr != 0 || cerr != 0) return -EIO;
    return 0;
}

/* ============================================================================
 * 2. Default Live Guest Runtime I/O Callbacks
 * ============================================================================ */

static int read_sym_u32(const dw8_mem_scan_symbol_table_t *symtab,
                        const char *name,
                        uint32_t *out_val) {
    if (!symtab || symtab->count == 0u) return 0;
    const dw8_guest_symbol_t *s = dw8_mem_scan_symtab_find(symtab, name);
    if (!s) return 0;
    return dw8_mem_scan_read_symbol(s, out_val);
}

static int default_live_observe(void *user_data,
                                const dw8_mem_scan_symbol_table_t *symtab,
                                uint32_t frame,
                                dw8_combat_observation_t *out_obs) {
    (void)user_data;
    if (!out_obs) return 0;
    memset(out_obs, 0, sizeof(*out_obs));
    out_obs->frame = frame;
    out_obs->dshow_playing = (dw8_dshow_is_playing && dw8_dshow_is_playing()) ? 1 : 0;
    out_obs->last_draws = dw8_d3d9_get_last_frame_draws ? dw8_d3d9_get_last_frame_draws() : 0u;

    if (dw8_nav_global_is_active && dw8_nav_global_is_active()) {
        dw8_nav_status_t nst;
        memset(&nst, 0, sizeof(nst));
        if (dw8_nav_global_get_status) {
            dw8_nav_global_get_status(&nst);
        }
        out_obs->nav_ready = (nst.verdict == DW8_NAV_VERDICT_PASS) ? 1 : 0;
    } else {
        out_obs->nav_ready = 1;
    }

    uint32_t world_va = 0u, col_va = 0u;
    if (dw8_probe_safe_rd32 &&
        dw8_probe_safe_rd32(DW8_COMBAT_WORLD_MGR_VA, &world_va) && world_va != 0u &&
        dw8_probe_safe_rd32(world_va + DW8_COMBAT_COL_MGR_OFF, &col_va) && col_va != 0u) {
        out_obs->world_3d_ready = 1;
    }

    uint32_t bstate = 0u, c8 = 0u, m_base = 0u, dd8 = 0u;
    int has_bstate = dw8_mem_scan_safe_read(DW8_COMBAT_BATTLE_RESULT_STATE_VA, 4u, &bstate);
    int has_c8     = dw8_mem_scan_safe_read(DW8_COMBAT_BATTLE_UNIT_MGR_VA, 4u, &c8) && (c8 != 0u);
    int has_m      = dw8_mem_scan_safe_read(DW8_COMBAT_PLAYER_CTRL_VA, 4u, &m_base) && (m_base != 0u);
    int has_dd8    = dw8_mem_scan_safe_read(DW8_COMBAT_BATTLE_FLOW_VA, 4u, &dd8) && (dd8 != 0u);
    if (has_bstate) {
        out_obs->battle_result_state = bstate;
    }
    if (symtab && symtab->count > 0u) {
        out_obs->ui_screen_ok = read_sym_u32(symtab, "ui_screen_id", &out_obs->ui_screen_id);
        out_obs->dialog_ok    = read_sym_u32(symtab, "dialog_active", &out_obs->dialog_active);
        if (out_obs->ui_screen_ok && out_obs->ui_screen_id == DW8_NAV_SCREEN_FREE_PREP) {
            out_obs->menu_cursor_ok = read_sym_u32(symtab, "prep_menu_cursor", &out_obs->menu_cursor);
        }
        if (!out_obs->menu_cursor_ok) {
            out_obs->menu_cursor_ok = read_sym_u32(symtab, "menu_cursor", &out_obs->menu_cursor);
        }
        (void)read_sym_u32(symtab, "selected_stage_id", &out_obs->stage_id);
        (void)read_sym_u32(symtab, "selected_officer_id", &out_obs->officer_id);
        (void)read_sym_u32(symtab, "ko_count", &out_obs->ko_count);
    } else if (has_m) {
        (void)dw8_mem_scan_safe_read(m_base + 0x128u, 4u, &out_obs->ko_count);
    }

    int has_2d_screen = (out_obs->ui_screen_ok && out_obs->ui_screen_id != 0u) ? 1 : 0;
    if (out_obs->world_3d_ready && !out_obs->dshow_playing && !has_2d_screen &&
        out_obs->last_draws >= 100u &&
        has_bstate && bstate == 6u && has_c8 && has_m && has_dd8) {
        out_obs->in_active_battle = 1;
    }
    return 1;
}

static void default_live_inject_key(void *user_data, uint8_t dik_code, int down) {
    (void)user_data;
    if (dw8_probe_inject_key) {
        dw8_probe_inject_key(dik_code, down);
    }
}

static void default_live_inject_axis(void *user_data, int axis_idx, int16_t value) {
    (void)user_data;
    (void)axis_idx;
    (void)value;
    /* Keep pure keyboard camera yaw by default on live host unless virtual gamepad is explicitly used */
}

static int default_live_force_victory(void *user_data) {
    (void)user_data;
    if (dw8_cheat_force_victory) {
        return dw8_cheat_force_victory();
    }
    return 0;
}

static int default_live_rearm_next_battle(void *user_data,
                                          const dw8_nav_prep_targets_t *next_prep,
                                          uint32_t current_frame,
                                          uint32_t nav_timeout_frames) {
    (void)user_data;
    if (dw8_cheat_rearm_for_next_battle) {
        dw8_cheat_rearm_for_next_battle();
    }
    if (dw8_nav_global_rearm_next_battle) {
        return dw8_nav_global_rearm_next_battle(next_prep, current_frame, nav_timeout_frames);
    }
    return -1;
}

static void default_live_sample_telemetry(void *user_data,
                                          uint32_t battle_idx,
                                          dw8_combat_soak_record_t *inout_rec) {
    (void)user_data;
    if (!inout_rec) return;

    /* On Warmup Battle 1 (after Vulkan/Dozen/D3D12 DSOs are dlopen'd), prefault static
     * ELF .text/.rodata & main .bss pages once so lazy code demand-paging across diverse
     * stages does not skew post-warmup VmRSS. */
    if (battle_idx <= 1u) {
        dw8_combat_prefault_static_elf_pages(1);
    }

    /* Flush deferred level-transition cold-page MADV_DONTNEED, Vulkan deferred destroys, & glibc arenas */
    if (dw8_level_watch_wait_reclaim_idle) {
        dw8_level_watch_wait_reclaim_idle();
    }
    if (dw8_combat_vk_drain_deferred_for_soak) {
        dw8_combat_vk_drain_deferred_for_soak();
    }
    if (dw8_mem_on_level_transition) {
        dw8_mem_on_level_transition();
    }
#if defined(__GLIBC__)
    (void)malloc_trim(0);
#endif

    double rss = 0.0, hwm = 0.0;
    if (dw8_combat_read_proc_rss_mib(&rss, &hwm) == 0) {
        inout_rec->rss_mib  = rss;
        inout_rec->vhwm_mib = hwm;
    }
    {
        double r_anon = 0.0, r_file = 0.0, r_shm = 0.0;
        dw8_combat_read_rss_breakdown_mib(&r_anon, &r_file, &r_shm);
        double h_span = 0.0, h_free = 0.0;
        unsigned h_fblks = 0u;
        if (dw8_heap_get_stats) {
            dw8_heap_stats_t hs_dbg;
            memset(&hs_dbg, 0, sizeof(hs_dbg));
            dw8_heap_get_stats(&hs_dbg);
            h_span = (double)(hs_dbg.cursor_va - DW8_HEAP_BASE) / (1024.0 * 1024.0);
            h_free = (double)hs_dbg.free_bytes / (1024.0 * 1024.0);
            h_fblks = hs_dbg.free_blocks;
        }
        double uord_mib = 0.0, ford_mib = 0.0, hblk_mib = 0.0;
#if defined(__GLIBC__)
        struct mallinfo2 mi = mallinfo2();
        uord_mib = (double)mi.uordblks / (1024.0 * 1024.0);
        ford_mib = (double)mi.fordblks / (1024.0 * 1024.0);
        hblk_mib = (double)mi.hblkhd   / (1024.0 * 1024.0);
#endif
        fprintf(stderr,
                "[soak-diag] b=%u anon_mib=%.3f file_mib=%.3f shmem_mib=%.3f "
                "guest_span=%.2f guest_free=%.2f fblks=%u "
                "uord=%.2fM ford=%.2fM mmap=%.2fM\n",
                battle_idx, r_anon, r_file, r_shm, h_span, h_free, h_fblks,
                uord_mib, ford_mib, hblk_mib);
        if (dw8_combat_vk_log_soak_diag) {
            dw8_combat_vk_log_soak_diag(battle_idx);
        }
    }

    uint64_t dn_calls = 0ULL;
    uint64_t dn_bytes = 0ULL;
    if (dw8_heap_get_stats) {
        dw8_heap_stats_t hs;
        memset(&hs, 0, sizeof(hs));
        dw8_heap_get_stats(&hs);
        dn_calls += hs.dontneed_calls;
        dn_bytes += hs.dontneed_bytes;
    }
    if (dw8_mem_get_gov_stats) {
        dw8_mem_gov_stats_t gs;
        memset(&gs, 0, sizeof(gs));
        dw8_mem_get_gov_stats(&gs);
        dn_calls += gs.stream_dontneed_calls;
        dn_bytes += gs.stream_dontneed_bytes;
    }
    inout_rec->madv_dontneed_calls = dn_calls;
    inout_rec->madv_dontneed_bytes = dn_bytes;

    if (dw8_combat_d3d9_get_and_reset_skeleton_nan_count) {
        inout_rec->skeleton_nan_count = dw8_combat_d3d9_get_and_reset_skeleton_nan_count();
    } else {
        inout_rec->skeleton_nan_count =
            __atomic_exchange_n(&g_local_skeleton_nan_total, 0ULL, __ATOMIC_RELAXED);
    }

    float tp_dbtp = -18.0f;
    uint64_t clipped = 0ULL;
    uint64_t blocks  = 0ULL;
    if (dw8_combat_audio_get_battle_stats) {
        dw8_combat_audio_get_battle_stats(&tp_dbtp, &clipped, &blocks);
    }
    if (dw8_combat_audio_reset_battle_stats) {
        dw8_combat_audio_reset_battle_stats();
    }
    inout_rec->audio_true_peak_dbtp  = (double)tp_dbtp;
    inout_rec->audio_clipped_samples = clipped;
}

static void default_live_request_clean_exit(void *user_data, uint32_t exit_at_frame) {
    (void)user_data;
    if (dw8_d3d9_set_max_frames) {
        dw8_d3d9_set_max_frames(exit_at_frame);
    }
}

/* ============================================================================
 * 3. Deterministic Full-Moveset Choreography (`DW8_COMBAT_CYCLE_FRAMES = 880`)
 * ============================================================================ */

static void apply_desired_inputs(dw8_combat_bot_t *bot,
                                 const uint8_t desired_keys[256],
                                 int16_t desired_rx_axis) {
    static const uint8_t k_combat_managed_diks[] = {
        DW8_COMBAT_DIK_MOVE_UP,
        DW8_COMBAT_DIK_MOVE_DOWN,
        DW8_COMBAT_DIK_MOVE_LEFT,
        DW8_COMBAT_DIK_MOVE_RIGHT,
        DW8_COMBAT_DIK_NORMAL_ATK,
        DW8_COMBAT_DIK_CHARGE_ATK,
        DW8_COMBAT_DIK_JUMP,
        DW8_COMBAT_DIK_MUSOU,
        DW8_COMBAT_DIK_GUARD,
        DW8_COMBAT_DIK_SWITCH_WPN,
        DW8_COMBAT_DIK_RAGE,
        DW8_COMBAT_DIK_CAM_UP,
        DW8_COMBAT_DIK_CAM_DOWN,
        DW8_COMBAT_DIK_CAM_LEFT,
        DW8_COMBAT_DIK_CAM_RIGHT,
        DW8_COMBAT_DIK_CAM_RESET,
        DW8_COMBAT_DIK_CMD_UP,
        DW8_COMBAT_DIK_CMD_RIGHT,
        DW8_COMBAT_DIK_CMD_DOWN,
        DW8_COMBAT_DIK_CMD_LEFT,
        DW8_COMBAT_DIK_SPACE,
        DW8_COMBAT_DIK_RETURN,
        DW8_COMBAT_DIK_F1,
        DW8_COMBAT_DIK_ESCAPE
    };
    for (size_t i = 0u; i < sizeof(k_combat_managed_diks); ++i) {
        uint8_t k = k_combat_managed_diks[i];
        uint8_t want = desired_keys[k] ? 1u : 0u;
        if (bot->held_keys[k] != want) {
            bot->held_keys[k] = want;
            if (bot->cfg.io.inject_key) {
                bot->cfg.io.inject_key(bot->cfg.io.user_data, k, (int)want);
            }
        }
    }
    if (bot->held_rx_axis != desired_rx_axis) {
        bot->held_rx_axis = desired_rx_axis;
        if (bot->cfg.io.inject_axis) {
            bot->cfg.io.inject_axis(bot->cfg.io.user_data, 2 /* RX */, desired_rx_axis);
        }
    }
}

static void release_all_combat_inputs(dw8_combat_bot_t *bot) {
    uint8_t zero_keys[256];
    memset(zero_keys, 0, sizeof(zero_keys));
    apply_desired_inputs(bot, zero_keys, 0);
    if (bot->results_key_down) {
        if (bot->cfg.io.inject_key) {
            bot->cfg.io.inject_key(bot->cfg.io.user_data, bot->results_active_dik, 0);
        }
        bot->results_key_down = 0;
    }
}

static void choreograph_combat_frame(dw8_combat_bot_t *bot, uint32_t combat_frame_0based) {
    uint8_t keys[256];
    memset(keys, 0, sizeof(keys));
    int16_t rx_axis = 0;
    uint32_t cf = combat_frame_0based % DW8_COMBAT_CYCLE_FRAMES;
    uint32_t new_bits = 0u;

    /* 1. Continuous 360-degree camera yaw & subtle pitch sweep across active combat */
    if (cf < 220u) {
        keys[DW8_COMBAT_DIK_CAM_RIGHT] = 1u;
        rx_axis = 28000;
        bot->status.camera_yaw_frames++;
    } else if (cf < 440u) {
        keys[DW8_COMBAT_DIK_CAM_LEFT] = 1u;
        rx_axis = -28000;
        bot->status.camera_yaw_frames++;
    } else if (cf >= 530u && cf < 590u) {
        keys[DW8_COMBAT_DIK_CAM_RIGHT] = 1u;
        rx_axis = 24000;
        bot->status.camera_yaw_frames++;
    }
    if (cf >= 100u && cf < 118u) {
        keys[DW8_COMBAT_DIK_CAM_DOWN] = 1u;
    } else if (cf >= 250u && cf < 268u) {
        keys[DW8_COMBAT_DIK_CAM_UP] = 1u;
    }
    if (bot->status.camera_yaw_frames >= DW8_COMBAT_CAMERA_360_FRAMES) {
        new_bits |= DW8_COMBAT_MOVE_CAMERA_360;
    }

    /* 2. Deterministic DW8 full-moveset state schedule (880-frame period) */
    if (cf < 96u) {
        /* Phase A [0..95]: N1 -> N2 -> N3 -> N4 -> N5 -> N6 normal attack string */
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if (cf >= 4u && cf < 88u) {
            uint32_t rel = cf - 4u;
            uint32_t hit = rel / 14u; /* 0..5 */
            uint32_t sub = rel % 14u;
            if (hit < 6u) {
                if (sub < 4u) {
                    keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
                }
                if (sub == 3u) {
                    new_bits |= (DW8_COMBAT_MOVE_N1 << hit);
                }
            }
        }
    } else if (cf < 136u) {
        /* Phase B1 [96..135]: C1 + EX follow-up */
        uint32_t sub = cf - 96u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if (sub >= 4u && sub < 8u)   keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 7u)               new_bits |= DW8_COMBAT_MOVE_C1;
        if (sub >= 20u && sub < 24u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
    } else if (cf < 184u) {
        /* Phase B2 [136..183]: N1 -> C2 + EX follow-up */
        uint32_t sub = cf - 136u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if (sub >= 4u && sub < 8u)   keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
        if (sub >= 17u && sub < 21u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 20u)              new_bits |= DW8_COMBAT_MOVE_C2;
        if (sub >= 32u && sub < 36u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
    } else if (cf < 240u) {
        /* Phase B3 [184..239]: N1..N2 -> C3 + EX1 follow-up */
        uint32_t sub = cf - 184u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        keys[DW8_COMBAT_DIK_MOVE_RIGHT] = (sub < 24u) ? 1u : 0u;
        if ((sub >= 4u && sub < 8u) || (sub >= 17u && sub < 21u)) {
            keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
        }
        if (sub >= 30u && sub < 34u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 33u)              new_bits |= DW8_COMBAT_MOVE_C3;
        if (sub >= 44u && sub < 48u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 47u)              new_bits |= DW8_COMBAT_MOVE_EX1;
    } else if (cf < 304u) {
        /* Phase B4 [240..303]: N1..N3 -> C4 + EX follow-up */
        uint32_t sub = cf - 240u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if ((sub >= 4u && sub < 8u) ||
            (sub >= 17u && sub < 21u) ||
            (sub >= 30u && sub < 34u)) {
            keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
        }
        if (sub >= 43u && sub < 47u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 46u)              new_bits |= DW8_COMBAT_MOVE_C4;
        if (sub >= 56u && sub < 60u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
    } else if (cf < 376u) {
        /* Phase B5 [304..375]: N1..N4 -> C5 + EX follow-up */
        uint32_t sub = cf - 304u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        keys[DW8_COMBAT_DIK_MOVE_LEFT] = (sub < 30u) ? 1u : 0u;
        if ((sub >= 4u && sub < 8u) ||
            (sub >= 17u && sub < 21u) ||
            (sub >= 30u && sub < 34u) ||
            (sub >= 43u && sub < 47u)) {
            keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
        }
        if (sub >= 55u && sub < 59u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 58u)              new_bits |= DW8_COMBAT_MOVE_C5;
        if (sub >= 66u && sub < 70u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
    } else if (cf < 460u) {
        /* Phase B6 [376..459]: N1..N5 -> C6 + EX2 follow-up */
        uint32_t sub = cf - 376u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if ((sub >= 4u && sub < 8u) ||
            (sub >= 16u && sub < 20u) ||
            (sub >= 28u && sub < 32u) ||
            (sub >= 40u && sub < 44u) ||
            (sub >= 52u && sub < 56u)) {
            keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
        }
        if (sub >= 64u && sub < 68u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 67u)              new_bits |= DW8_COMBAT_MOVE_C6;
        if (sub >= 75u && sub < 79u) keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        if (sub == 78u)              new_bits |= DW8_COMBAT_MOVE_EX2;
    } else if (cf < 528u) {
        /* Phase C [460..527]: Guard + Switch Counter (易武反击) -> Switch Attack (易武) back to EX weapon */
        uint32_t sub = cf - 460u;
        if (sub < 24u) {
            keys[DW8_COMBAT_DIK_GUARD] = 1u;
        }
        if (sub >= 14u && sub < 20u) {
            keys[DW8_COMBAT_DIK_SWITCH_WPN] = 1u; /* Wpn 0 -> Wpn 1 (Switch Counter / Attack) */
        }
        if (sub >= 44u && sub < 50u) {
            keys[DW8_COMBAT_DIK_SWITCH_WPN] = 1u; /* Wpn 1 -> Wpn 0 (restore primary EX weapon) */
        }
        if (sub == 49u) {
            new_bits |= DW8_COMBAT_MOVE_WEAPON_SWITCH;
        }
    } else if (cf < 600u) {
        /* Phase D [528..599]: Storm Rush (暴风连击: J+I activation + rapid J flurry) */
        uint32_t sub = cf - 528u;
        keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
        if (sub >= 4u && sub < 10u) {
            keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
            keys[DW8_COMBAT_DIK_CHARGE_ATK] = 1u;
        } else if (sub >= 14u && sub < 62u) {
            if (((sub - 14u) % 6u) < 3u) {
                keys[DW8_COMBAT_DIK_NORMAL_ATK] = 1u;
            }
        }
        if (sub == 61u) {
            new_bits |= DW8_COMBAT_MOVE_STORM_RUSH;
        }
    } else if (cf < 664u) {
        /* Phase E1 [600..663]: Ground Musou 1 (地面无双 1) */
        uint32_t sub = cf - 600u;
        if (sub >= 6u && sub < 14u) {
            keys[DW8_COMBAT_DIK_MUSOU] = 1u;
        }
        if (sub == 13u) {
            new_bits |= DW8_COMBAT_MOVE_MUSOU_GROUND;
        }
    } else if (cf < 732u) {
        /* Phase E2 [664..731]: Aerial Musou (跳跃 -> 空中无双) */
        uint32_t sub = cf - 664u;
        if (sub >= 4u && sub < 10u) {
            keys[DW8_COMBAT_DIK_JUMP] = 1u;
        } else if (sub >= 20u && sub < 28u) {
            keys[DW8_COMBAT_DIK_MUSOU] = 1u;
        }
        if (sub == 27u) {
            new_bits |= DW8_COMBAT_MOVE_MUSOU_AERIAL;
        }
    } else if (cf < 800u) {
        /* Phase E3 [732..799]: R1 + Musou / Musou 2 (投技/第二地面无双) */
        uint32_t sub = cf - 732u;
        if (sub >= 4u && sub < 18u) {
            keys[DW8_COMBAT_DIK_SWITCH_WPN] = 1u;
        }
        if (sub >= 8u && sub < 16u) {
            keys[DW8_COMBAT_DIK_MUSOU] = 1u;
        }
        if (sub == 15u) {
            new_bits |= DW8_COMBAT_MOVE_MUSOU_R1;
        }
    } else {
        /* Phase F [800..879]: Rage Awakening (觉醒 '.') -> sustained True Rage Musou (真觉醒乱舞) */
        uint32_t sub = cf - 800u;
        if (sub >= 2u && sub < 8u) {
            keys[DW8_COMBAT_DIK_RAGE] = 1u;
        } else if (sub >= 16u && sub < 76u) {
            keys[DW8_COMBAT_DIK_MOVE_UP] = 1u;
            keys[DW8_COMBAT_DIK_MUSOU]   = 1u;
        }
        if (sub == 75u) {
            new_bits |= DW8_COMBAT_MOVE_TRUE_RAGE;
        }
    }

    bot->status.current_moves_executed    |= new_bits;
    bot->status.cumulative_moves_executed |= new_bits;
    if (bot->cfg.skip_force_victory && combat_frame_0based < 160u) {
        /* Dismiss Ambition Mode 3D Camp intro narrator dialog boxes ('▼', PC Confirm = 'M' / Enter)
         * before free-roam movement begins so --camp-tour genuinely tours Tongquetai Camp. */
        memset(keys, 0, sizeof(keys));
        rx_axis = 0;
        if ((combat_frame_0based % 16u) < 4u) {
            keys[DW8_COMBAT_DIK_JUMP]   = 1u;
            keys[DW8_COMBAT_DIK_RETURN] = 1u;
        } else if ((combat_frame_0based % 16u) >= 8u && (combat_frame_0based % 16u) < 12u) {
            keys[DW8_COMBAT_DIK_SPACE]  = 1u;
        }
    } else if (!bot->cfg.skip_force_victory &&
               bot->cfg.io.observe == default_live_observe &&
               combat_frame_0based >= 34u && combat_frame_0based < 84u) {
        static int s_keep_cutscene = -1;
        if (s_keep_cutscene < 0) {
            const char *kc = getenv("DW8_BOT_KEEP_3D_CUTSCENE");
            s_keep_cutscene = (kc && kc[0] == '1') ? 1 : 0;
        }
        if (!s_keep_cutscene) {
            if (combat_frame_0based >= 44u && combat_frame_0based < 56u &&
                bot->status.last_ui_screen_id != 0u) {
                bot->intro_pause_detected = 1u;
            }
            if (!bot->intro_pause_detected || combat_frame_0based < 62u) {
                memset(keys, 0, sizeof(keys));
                rx_axis = 0;
                if (combat_frame_0based >= 36u && combat_frame_0based < 40u) {
                    keys[DW8_COMBAT_DIK_F1] = 1u;
                } else if (combat_frame_0based >= 56u && combat_frame_0based < 60u) {
                    keys[bot->intro_pause_detected ? DW8_COMBAT_DIK_ESCAPE : DW8_COMBAT_DIK_CMD_LEFT] = 1u;
                } else if (!bot->intro_pause_detected &&
                           combat_frame_0based >= 76u && combat_frame_0based < 80u) {
                    keys[DW8_COMBAT_DIK_MUSOU] = 1u;
                }
            }
        }
    }
    apply_desired_inputs(bot, keys, rx_axis);
}

/* ============================================================================
 * 4. Post-Victory Results -> Prep Screen Confirmation & Multi-Battle Controller
 * ============================================================================ */

void dw8_combat_config_set_defaults(dw8_combat_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled                  = 0;
    cfg->combat_frames_per_battle = DW8_COMBAT_DEFAULT_FRAMES;
    cfg->soak_battles             = 1u;
    cfg->results_timeout_frames   = DW8_COMBAT_RESULTS_TIMEOUT;
    cfg->per_battle_nav_timeout   = DW8_NAV_DEFAULT_TIMEOUT_FRAMES;
    cfg->results_cooldown_frames  = 6u;
    cfg->results_hold_frames      = 2u;
    cfg->strict_exit_on_fail      = 1;
    cfg->symbols_json_path        = DW8_COMBAT_DEFAULT_SYMBOLS_PATH;
}

static int try_load_symtab_with_exe_fallback(dw8_mem_scan_symbol_table_t *symtab,
                                             const char *path) {
    if (!symtab || !path || !path[0]) return -1;
    if (dw8_mem_scan_import_symbols_json(symtab, path) == 0) {
        return 0;
    }
    if (path[0] == '/') return -1;

    char exe_buf[2048];
    ssize_t n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1u);
    if (n <= 0) return -1;
    exe_buf[n] = '\0';
    char *slash = strrchr(exe_buf, '/');
    if (!slash) return -1;
    *slash = '\0';
    char cand[4096];
    snprintf(cand, sizeof(cand), "%s/../../%s", exe_buf, path);
    if (dw8_mem_scan_import_symbols_json(symtab, cand) == 0) {
        return 0;
    }
    snprintf(cand, sizeof(cand), "%s/../%s", exe_buf, path);
    return dw8_mem_scan_import_symbols_json(symtab, cand);
}

static int parse_env_roster_spec_entry(uint32_t battle_idx_1based,
                                       dw8_combat_roster_entry_t *out_entry) {
    const char *spec = getenv("DW8_COMBAT_ROSTER_SPEC");
    if (!spec || !spec[0] || battle_idx_1based == 0u || !out_entry) return 0;
    const char *p = spec;
    uint32_t cur = 1u;
    while (*p && cur < battle_idx_1based) {
        const char *semi = strchr(p, ';');
        if (!semi) return 0;
        p = semi + 1;
        cur++;
    }
    unsigned stg = 0u, off = 0u, w0 = 0u, w1 = 0u, diff = 2u;
    int n = sscanf(p, "%u,%u,%u,%u,%u", &stg, &off, &w0, &w1, &diff);
    if (n < 4) return 0;
    out_entry->stage_id    = (uint32_t)stg;
    out_entry->officer_id  = (uint32_t)off;
    out_entry->weapon_id_0 = (uint32_t)w0;
    out_entry->weapon_id_1 = (uint32_t)w1;
    out_entry->difficulty  = (uint32_t)((n >= 5) ? diff : 2u);
    return 1;
}

static void resolve_target_for_battle(const dw8_combat_bot_t *bot,
                                      uint32_t battle_idx_1based,
                                      dw8_combat_roster_entry_t *out_entry) {
    dw8_combat_get_roster_entry(battle_idx_1based, out_entry);
    if (parse_env_roster_spec_entry(battle_idx_1based, out_entry)) {
        return;
    }
    if (battle_idx_1based == 1u && bot->cfg.has_initial_override) {
        *out_entry = bot->cfg.initial_override;
    }
}

int dw8_combat_bot_init(dw8_combat_bot_t *bot,
                        const dw8_combat_config_t *cfg,
                        const dw8_mem_scan_symbol_table_t *preloaded_symtab) {
    if (!bot || !cfg) return -1;
    memset(bot, 0, sizeof(*bot));
    bot->cfg = *cfg;

    if (bot->cfg.combat_frames_per_battle == 0u) {
        bot->cfg.combat_frames_per_battle = DW8_COMBAT_DEFAULT_FRAMES;
    }
    if (bot->cfg.soak_battles == 0u) {
        bot->cfg.soak_battles = 1u;
    }
    if (bot->cfg.soak_battles > DW8_COMBAT_MAX_SOAK_BATTLES) {
        bot->cfg.soak_battles = DW8_COMBAT_MAX_SOAK_BATTLES;
    }
    if (bot->cfg.results_timeout_frames == 0u) {
        bot->cfg.results_timeout_frames = DW8_COMBAT_RESULTS_TIMEOUT;
    }
    if (bot->cfg.per_battle_nav_timeout == 0u) {
        bot->cfg.per_battle_nav_timeout = DW8_NAV_DEFAULT_TIMEOUT_FRAMES;
    }
    if (bot->cfg.results_cooldown_frames < DW8_NAV_MIN_COOLDOWN_FRAMES) {
        bot->cfg.results_cooldown_frames = DW8_NAV_MIN_COOLDOWN_FRAMES;
    }
    if (bot->cfg.results_hold_frames == 0u) {
        bot->cfg.results_hold_frames = 4u;
    }

    if (!bot->cfg.io.observe)            bot->cfg.io.observe            = default_live_observe;
    if (!bot->cfg.io.inject_key)         bot->cfg.io.inject_key         = default_live_inject_key;
    if (!bot->cfg.io.inject_axis)        bot->cfg.io.inject_axis        = default_live_inject_axis;
    if (!bot->cfg.io.force_victory)      bot->cfg.io.force_victory      = default_live_force_victory;
    if (!bot->cfg.io.rearm_next_battle)  bot->cfg.io.rearm_next_battle  = default_live_rearm_next_battle;
    if (!bot->cfg.io.sample_telemetry)   bot->cfg.io.sample_telemetry   = default_live_sample_telemetry;
    if (!bot->cfg.io.request_clean_exit) bot->cfg.io.request_clean_exit = default_live_request_clean_exit;

    dw8_mem_scan_symtab_init(&bot->symtab);
    if (preloaded_symtab) {
        bot->symtab = *preloaded_symtab;
        bot->symtab_loaded = 1;
    } else if (bot->cfg.symbols_json_path && bot->cfg.symbols_json_path[0]) {
        if (try_load_symtab_with_exe_fallback(&bot->symtab, bot->cfg.symbols_json_path) == 0) {
            bot->symtab_loaded = 1;
        }
    }

    bot->status.target_battles = bot->cfg.soak_battles;
    if (!bot->cfg.enabled) {
        bot->status.verdict = DW8_COMBAT_VERDICT_IDLE;
        bot->status.phase   = DW8_COMBAT_PHASE_IDLE;
        snprintf(bot->status.reason, sizeof(bot->status.reason), "idle");
    } else {
        bot->status.verdict            = DW8_COMBAT_VERDICT_IN_PROGRESS;
        bot->status.phase              = DW8_COMBAT_PHASE_WAIT_BATTLE;
        bot->status.current_battle_idx = 1u;
        resolve_target_for_battle(bot, 1u, &bot->cur_target);
        snprintf(bot->status.reason, sizeof(bot->status.reason), "waiting_for_battle_1");
    }
    bot->initialized = 1;
    return 0;
}

void dw8_combat_bot_destroy(dw8_combat_bot_t *bot) {
    if (!bot) return;
    if (bot->initialized) {
        release_all_combat_inputs(bot);
    }
    bot->initialized = 0;
}

static void mark_combat_nav_fail(dw8_combat_bot_t *bot,
                                 const dw8_combat_observation_t *obs,
                                 const char *why) {
    release_all_combat_inputs(bot);
    bot->status.verdict = DW8_COMBAT_VERDICT_NAV_FAIL;
    bot->status.phase   = DW8_COMBAT_PHASE_NAV_FAIL;
    snprintf(bot->status.reason, sizeof(bot->status.reason), "%s",
             why ? why : "combat/post-victory transition timeout");
    fprintf(stderr,
            "[combat-bot] NAV_FAIL frame=%u battle=%u/%u ui_screen=0x%08X cursor=%u "
            "dialog=%u bres=%u world3d=%d reason=\"%s\"\n",
            obs->frame,
            bot->status.current_battle_idx,
            bot->status.target_battles,
            obs->ui_screen_id,
            obs->menu_cursor,
            obs->dialog_active,
            obs->battle_result_state,
            obs->world_3d_ready,
            bot->status.reason);
}

static int results_press_key(dw8_combat_bot_t *bot,
                             const dw8_combat_observation_t *obs,
                             uint8_t dik_code,
                             const char *tag) {
    if (bot->results_key_down) return 0;
    if (obs->frame < bot->results_next_press_frame) return 0;

    /* Hard Exit Game slot guard if ever on Main Menu */
    if ((dik_code == DW8_COMBAT_DIK_RETURN ||
         dik_code == DW8_COMBAT_DIK_JUMP ||
         dik_code == DW8_COMBAT_DIK_SPACE) &&
        obs->ui_screen_ok &&
        obs->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU &&
        obs->menu_cursor == DW8_NAV_MAIN_MENU_EXIT_SLOT) {
        return 0;
    }

    bot->results_key_down         = 1;
    bot->results_active_dik       = dik_code;
    bot->results_release_frame    = obs->frame + bot->cfg.results_hold_frames;
    bot->results_next_press_frame = bot->results_release_frame + bot->cfg.results_cooldown_frames;
    bot->results_press_seq++;
    bot->status.results_keys_injected++;

    if (bot->cfg.io.inject_key) {
        bot->cfg.io.inject_key(bot->cfg.io.user_data, dik_code, 1);
    }
    fprintf(stderr,
            "[combat-bot] frame=%u battle=%u PRESS dik=0x%02X screen=0x%08X dlg=%u bres=%u tag=%s\n",
            obs->frame,
            bot->status.current_battle_idx,
            (unsigned)dik_code,
            obs->ui_screen_id,
            obs->dialog_active,
            obs->battle_result_state,
            tag ? tag : "results");
    return 1;
}

static void release_expired_results_key(dw8_combat_bot_t *bot, uint32_t frame) {
    if (bot->results_key_down && frame >= bot->results_release_frame) {
        if (bot->cfg.io.inject_key) {
            bot->cfg.io.inject_key(bot->cfg.io.user_data, bot->results_active_dik, 0);
        }
        bot->results_key_down = 0;
    }
}

static int is_returned_to_prep_or_main(const dw8_combat_observation_t *obs) {
    /* Note: Launch.exe keeps the 0x00AAEEF4 world manager singleton allocated
     * once Battle 1 has run, even when back on 2D Free Mode Prep (0x00A14A74, ~68 draws).
     * Gate strictly on 2D ui_screen_id == FREE_PREP / MAIN_MENU with no active 3D battle,
     * FMV, or modal dialog. */
    if (obs->in_active_battle || obs->dshow_playing) return 0;
    if (!obs->ui_screen_ok) return 0;
    if (obs->dialog_ok && obs->dialog_active != 0u) return 0;
    return (obs->ui_screen_id == DW8_NAV_SCREEN_FREE_PREP ||
            obs->ui_screen_id == DW8_NAV_SCREEN_MAIN_MENU) ? 1 : 0;
}

static int is_single_battle_post_victory_settled(const dw8_combat_bot_t *bot,
                                                 const dw8_combat_observation_t *obs) {
    if (is_returned_to_prep_or_main(obs)) return 1;
    if (!bot || bot->status.target_battles > 1u) return 0;
    if (bot->cfg.io.observe != default_live_observe) return 0;
    if (bot->cfg.rss_soak_jsonl_path && bot->cfg.rss_soak_jsonl_path[0]) return 0;
    static int s_fast_pv = -1;
    if (s_fast_pv < 0) {
        const char *e = getenv("DW8_BOT_FAST_POST_VICTORY");
        s_fast_pv = (e && e[0] == '1') ? 1 : 0;
    }
    if (s_fast_pv > 0 && obs->battle_result_state == 2u &&
        obs->frame > bot->victory_phase_enter_frame &&
        (obs->frame - bot->victory_phase_enter_frame) >= 10u) {
        return 1;
    }
    if (obs->in_active_battle) return 0;
    if (obs->dshow_playing) {
        if (obs->battle_result_state == 2u &&
            obs->frame > bot->victory_phase_enter_frame &&
            (obs->frame - bot->victory_phase_enter_frame) >= 60u) {
            return 1;
        }
        return 0;
    }
    if (!obs->ui_screen_ok) return 0;
    if (obs->dialog_ok && obs->dialog_active != 0u) return 0;
    return (obs->ui_screen_id == DW8_COMBAT_SCREEN_RESULTS ||
            obs->ui_screen_id == DW8_NAV_SCREEN_CHALLENGE_RES ||
            obs->ui_screen_id == DW8_NAV_SCREEN_CHALLENGE ||
            obs->ui_screen_id == DW8_NAV_SCREEN_STORY_PREP ||
            obs->ui_screen_id == DW8_NAV_SCREEN_STORY_MENU) ? 1 : 0;
}

static int record_completed_battle_and_advance(dw8_combat_bot_t *bot,
                                               const dw8_combat_observation_t *obs) {
    uint32_t bidx = bot->status.current_battle_idx;
    dw8_combat_soak_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.battle_idx            = bidx;
    rec.stage_id              = bot->cur_target.stage_id;
    rec.officer_id            = bot->cur_target.officer_id;
    rec.weapon_id_0           = bot->cur_target.weapon_id_0;
    rec.weapon_id_1           = bot->cur_target.weapon_id_1;
    rec.audio_true_peak_dbtp  = -18.0;
    rec.peak_draws            = bot->battle_peak_draws;
    rec.ko_count              = bot->battle_max_ko;
    rec.combat_frames         = bot->status.current_combat_frames;
    rec.moves_executed        = bot->status.current_moves_executed;
    rec.transition_frame      = obs->frame;

    if (bot->cfg.io.sample_telemetry) {
        bot->cfg.io.sample_telemetry(bot->cfg.io.user_data, bidx, &rec);
    }

    if (bot->record_count < DW8_COMBAT_MAX_SOAK_BATTLES) {
        bot->records[bot->record_count++] = rec;
    }
    bot->status.battles_completed = bidx;

    if (bot->cfg.rss_soak_jsonl_path && bot->cfg.rss_soak_jsonl_path[0]) {
        int trunc = (bot->soak_file_truncated == 0) ? 1 : 0;
        int wrc = dw8_combat_append_soak_jsonl(bot->cfg.rss_soak_jsonl_path, &rec, trunc);
        if (wrc != 0) {
            mark_combat_nav_fail(bot, obs, "failed to write battle-boundary JSONL record");
            return -1;
        }
        bot->soak_file_truncated = 1;
    }

    fprintf(stderr,
            "[RSS_SOAK] battle_idx=%u stage_id=%u officer_id=%u rss_mib=%.3f vhwm_mib=%.3f "
            "madv_dontneed_calls=%llu madv_dontneed_bytes=%llu skeleton_nan_count=%llu "
            "audio_true_peak_dbtp=%.3f audio_clipped_samples=%llu peak_draws=%u ko_count=%u "
            "combat_frames=%u moves=0x%06X frame=%u\n",
            rec.battle_idx,
            rec.stage_id,
            rec.officer_id,
            rec.rss_mib,
            rec.vhwm_mib,
            (unsigned long long)rec.madv_dontneed_calls,
            (unsigned long long)rec.madv_dontneed_bytes,
            (unsigned long long)rec.skeleton_nan_count,
            rec.audio_true_peak_dbtp,
            (unsigned long long)rec.audio_clipped_samples,
            rec.peak_draws,
            rec.ko_count,
            rec.combat_frames,
            rec.moves_executed,
            rec.transition_frame);
    fflush(stderr);

    if (bidx >= bot->status.target_battles) {
        bot->status.verdict = DW8_COMBAT_VERDICT_PASS;
        bot->status.phase   = DW8_COMBAT_PHASE_DONE;
        snprintf(bot->status.reason, sizeof(bot->status.reason), "all_battles_completed");
        if (bot->cfg.io.request_clean_exit) {
            uint32_t exit_f = obs->frame + 2u;
            if (bot->cfg.min_exit_frame > 0u && (bot->cfg.min_exit_frame + 2u) > exit_f) {
                exit_f = bot->cfg.min_exit_frame + 2u;
            }
            bot->cfg.io.request_clean_exit(bot->cfg.io.user_data, exit_f);
        }
        return 0;
    }

    /* Rearm navigation & cheats for Battle (bidx + 1) in the SAME process! */
    uint32_t next_idx = bidx + 1u;
    resolve_target_for_battle(bot, next_idx, &bot->cur_target);

    dw8_nav_prep_targets_t next_prep;
    memset(&next_prep, 0, sizeof(next_prep));
    next_prep.has_stage_id   = 1; next_prep.stage_id    = bot->cur_target.stage_id;
    next_prep.has_officer_id = 1; next_prep.officer_id  = bot->cur_target.officer_id;
    next_prep.has_weapon_0   = 1; next_prep.weapon_id_0 = bot->cur_target.weapon_id_0;
    next_prep.has_weapon_1   = 1; next_prep.weapon_id_1 = bot->cur_target.weapon_id_1;
    next_prep.has_difficulty = 1; next_prep.difficulty  = bot->cur_target.difficulty;

    if (!bot->cfg.io.rearm_next_battle ||
        bot->cfg.io.rearm_next_battle(bot->cfg.io.user_data,
                                      &next_prep,
                                      obs->frame,
                                      bot->cfg.per_battle_nav_timeout) != 0) {
        mark_combat_nav_fail(bot, obs, "failed to rearm navigator for next soak battle");
        return -1;
    }

    bot->status.current_battle_idx     = next_idx;
    bot->status.current_combat_frames  = 0u;
    bot->status.current_moves_executed = 0u;
    bot->status.camera_yaw_frames      = 0u;
    bot->status.phase                  = DW8_COMBAT_PHASE_WAIT_BATTLE;
    bot->battle_peak_draws             = 0u;
    bot->battle_max_ko                 = 0u;
    bot->low_draw_cutscene_streak      = 0u;
    bot->prep_return_stable_frames     = 0u;
    bot->dialog_persist_frames         = 0u;
    snprintf(bot->status.reason, sizeof(bot->status.reason),
             "loading_battle_%u_stage_%u_officer_%u",
             next_idx, bot->cur_target.stage_id, bot->cur_target.officer_id);
    return 0;
}

dw8_combat_verdict_t dw8_combat_bot_step(dw8_combat_bot_t *bot, uint32_t frame) {
    if (!bot || !bot->initialized || !bot->cfg.enabled) {
        return DW8_COMBAT_VERDICT_IDLE;
    }
    if (bot->status.verdict == DW8_COMBAT_VERDICT_NAV_FAIL) {
        return DW8_COMBAT_VERDICT_NAV_FAIL;
    }
    if (bot->status.verdict == DW8_COMBAT_VERDICT_PASS) {
        return DW8_COMBAT_VERDICT_PASS;
    }

    release_expired_results_key(bot, frame);

    dw8_combat_observation_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.frame = frame;
    if (bot->cfg.io.observe) {
        (void)bot->cfg.io.observe(bot->cfg.io.user_data, &bot->symtab, frame, &obs);
    }

    bot->status.last_frame               = frame;
    bot->status.last_ui_screen_id        = obs.ui_screen_id;
    bot->status.last_battle_result_state = obs.battle_result_state;

    switch (bot->status.phase) {
        case DW8_COMBAT_PHASE_WAIT_BATTLE: {
            if (!obs.nav_ready) {
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }
            if (!obs.in_active_battle) {
                /* Nav reached 3D world, skip any remaining intro briefing until bstate == 6 */
                if (obs.ui_screen_ok && obs.ui_screen_id == 0x00A1A95Cu) {
                    (void)results_press_key(bot, &obs, DW8_COMBAT_DIK_ESCAPE, "wait_battle_unpause");
                } else if (obs.dshow_playing || obs.world_3d_ready) {
                    uint8_t sk = (bot->results_press_seq % 2u == 0u)
                                     ? DW8_COMBAT_DIK_SPACE
                                     : DW8_COMBAT_DIK_RETURN;
                    (void)results_press_key(bot, &obs, sk, "wait_battle_intro_skip");
                }
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            /* Entered active 3D battle! Reset per-battle DSP/skeleton counters & start moveset */
            if (bot->results_key_down) {
                if (bot->cfg.io.inject_key) {
                    bot->cfg.io.inject_key(bot->cfg.io.user_data, bot->results_active_dik, 0);
                }
                bot->results_key_down = 0;
            }
            if (dw8_combat_audio_reset_battle_stats) {
                dw8_combat_audio_reset_battle_stats();
            }
            dw8_combat_reset_skeleton_nan_total();

            bot->battle_enter_frame            = frame;
            bot->battle_peak_draws             = obs.last_draws;
            bot->battle_max_ko                 = obs.ko_count;
            bot->low_draw_cutscene_streak      = 0u;
            bot->intro_pause_detected          = 0u;
            bot->status.current_combat_frames  = 0u;
            bot->status.current_moves_executed = 0u;
            bot->status.camera_yaw_frames      = 0u;
            bot->status.phase                  = DW8_COMBAT_PHASE_ACTIVE_COMBAT;
            if (!bot->cfg.has_initial_override && bot->status.current_battle_idx == 1u) {
                if (obs.stage_id != 0u || obs.officer_id != 0u) {
                    bot->cur_target.stage_id   = obs.stage_id;
                    bot->cur_target.officer_id = obs.officer_id;
                }
            }
            fprintf(stderr,
                    "[combat-bot] BATTLE_START battle=%u/%u frame=%u stage=%u officer=%u draws=%u\n",
                    bot->status.current_battle_idx,
                    bot->status.target_battles,
                    frame,
                    bot->cur_target.stage_id,
                    bot->cur_target.officer_id,
                    obs.last_draws);
            /* Fall through to execute combat frame 0 immediately */
        }
        /* fallthrough */
        case DW8_COMBAT_PHASE_ACTIVE_COMBAT: {
            if (obs.last_draws > bot->battle_peak_draws) {
                bot->battle_peak_draws = obs.last_draws;
            }
            if (obs.ko_count > bot->battle_max_ko) {
                bot->battle_max_ko = obs.ko_count;
            }

            /* If battle already naturally won (battle_result_state == 2), proceed to results */
            if (obs.battle_result_state == 2u &&
                bot->status.current_combat_frames >= DW8_COMBAT_CYCLE_FRAMES) {
                release_all_combat_inputs(bot);
                bot->status.phase          = DW8_COMBAT_PHASE_RESULTS_RETURN;
                bot->victory_phase_enter_frame = frame;
                bot->prep_return_stable_frames = 0u;
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            /* Skip mid-battle FMV or low-draw officer intro cutscene without burning combat budget */
            if (obs.dshow_playing) {
                release_all_combat_inputs(bot);
                (void)results_press_key(bot, &obs, DW8_COMBAT_DIK_SPACE, "mid_battle_fmv_skip");
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }
            if (!obs.in_active_battle) {
                release_all_combat_inputs(bot);
                if (obs.ui_screen_ok && obs.ui_screen_id == 0x00A1A95Cu) {
                    (void)results_press_key(bot, &obs, DW8_COMBAT_DIK_ESCAPE, "mid_battle_unpause");
                } else if (obs.world_3d_ready) {
                    (void)results_press_key(bot, &obs, DW8_COMBAT_DIK_SPACE, "mid_battle_event_skip");
                }
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            uint32_t cf_idx = bot->status.current_combat_frames;
            choreograph_combat_frame(bot, cf_idx);
            bot->status.current_combat_frames = cf_idx + 1u;

            if (bot->status.current_combat_frames >= bot->cfg.combat_frames_per_battle) {
                release_all_combat_inputs(bot);
                if (bot->cfg.skip_force_victory) {
                    /* 3D Camp Hub tour (e.g. Ambition Tongquetai): complete cleanly without
                     * injecting battle-only L_00901580 force_victory() into Camp Hub state. */
                    if (record_completed_battle_and_advance(bot, &obs) != 0) {
                        return DW8_COMBAT_VERDICT_NAV_FAIL;
                    }
                    return bot->status.verdict;
                }
                bot->status.phase              = DW8_COMBAT_PHASE_TRIGGER_VICTORY;
                bot->victory_phase_enter_frame = frame;
            }
            return DW8_COMBAT_VERDICT_IN_PROGRESS;
        }

        case DW8_COMBAT_PHASE_TRIGGER_VICTORY: {
            if (obs.last_draws > bot->battle_peak_draws) {
                bot->battle_peak_draws = obs.last_draws;
            }
            if (obs.ko_count > bot->battle_max_ko) {
                bot->battle_max_ko = obs.ko_count;
            }

            int fv_ok = 0;
            if (obs.battle_result_state == 2u) {
                fv_ok = 1;
            } else if (bot->cfg.io.force_victory &&
                       bot->cfg.io.force_victory(bot->cfg.io.user_data)) {
                bot->status.force_victory_calls++;
                fv_ok = 1;
            }

            if (fv_ok) {
                fprintf(stderr,
                        "[combat-bot] FORCE_VICTORY battle=%u/%u frame=%u combat_frames=%u "
                        "moves=0x%06X peak_draws=%u ko=%u\n",
                        bot->status.current_battle_idx,
                        bot->status.target_battles,
                        frame,
                        bot->status.current_combat_frames,
                        bot->status.current_moves_executed,
                        bot->battle_peak_draws,
                        bot->battle_max_ko);
                bot->status.phase              = DW8_COMBAT_PHASE_RESULTS_RETURN;
                bot->victory_phase_enter_frame = frame;
                bot->prep_return_stable_frames = 0u;
                bot->dialog_persist_frames     = 0u;
                bot->results_next_press_frame  = frame + 15u;
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            if ((frame - bot->victory_phase_enter_frame) >= 300u) {
                mark_combat_nav_fail(bot, &obs, "force_victory() failed to latch battle_result_state=2");
                return DW8_COMBAT_VERDICT_NAV_FAIL;
            }
            return DW8_COMBAT_VERDICT_IN_PROGRESS;
        }

        case DW8_COMBAT_PHASE_RESULTS_RETURN: {
            /* For single-battle mode without RSS soak output, reaching 2D Battle Results (0x00A154C0),
             * Challenge Results (0x00A1AADC), Story Next-Battle Prep (0x00A14F24), or returning to Prep
             * all cleanly verify victory transition; when soak_battles > 1 or rss_soak_jsonl_path is set,
             * we ALWAYS complete the full return to Free Mode Prep (0x00A14A74 / Main Menu) so
             * post-unload VmRSS & MADV_DONTNEED are measured identically! */
            if (is_single_battle_post_victory_settled(bot, &obs)) {
                bot->prep_return_stable_frames++;
                if (bot->prep_return_stable_frames == 6u) {
                    if (dw8_level_watch_wait_reclaim_idle) {
                        dw8_level_watch_wait_reclaim_idle();
                    }
                    if (dw8_mem_on_level_transition) {
                        dw8_mem_on_level_transition();
                    }
                    if (dw8_combat_vk_request_post_present_drain) {
                        dw8_combat_vk_request_post_present_drain(4u);
                    }
                }
                if (bot->prep_return_stable_frames >= 12u) {
                    if (record_completed_battle_and_advance(bot, &obs) != 0) {
                        return DW8_COMBAT_VERDICT_NAV_FAIL;
                    }
                    return bot->status.verdict;
                }
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }
            bot->prep_return_stable_frames = 0u;

            if ((frame - bot->victory_phase_enter_frame) >= bot->cfg.results_timeout_frames) {
                mark_combat_nav_fail(bot, &obs, "exceeded results_timeout_frames returning from Victory to Prep");
                return DW8_COMBAT_VERDICT_NAV_FAIL;
            }

            if (obs.dshow_playing) {
                (void)results_press_key(bot, &obs, DW8_COMBAT_DIK_SPACE, "results_skip_fmv");
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            if (obs.dialog_ok && obs.dialog_active != 0u) {
                bot->dialog_persist_frames++;
                uint8_t dk = (bot->dialog_persist_frames > 96u &&
                              (bot->results_press_seq % 2u == 1u))
                                 ? DW8_COMBAT_DIK_ESCAPE
                                 : DW8_COMBAT_DIK_RETURN;
                (void)results_press_key(bot, &obs, dk, "results_dialog_confirm");
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }
            bot->dialog_persist_frames = 0u;

            if ((!obs.ui_screen_ok || obs.ui_screen_id == 0u) && obs.world_3d_ready) {
                uint8_t wk = (bot->results_press_seq % 2u == 0u)
                                 ? DW8_COMBAT_DIK_SPACE
                                 : DW8_COMBAT_DIK_RETURN;
                (void)results_press_key(bot, &obs, wk, "victory_3d_outro_skip");
                return DW8_COMBAT_VERDICT_IN_PROGRESS;
            }

            /* 2D Battle Results (0x00A154C0) & reward summary pages -> confirm back to Prep */
            uint8_t ck = (bot->results_press_seq % 4u == 3u)
                             ? DW8_COMBAT_DIK_JUMP
                             : DW8_COMBAT_DIK_RETURN;
            (void)results_press_key(bot, &obs, ck, "results_confirm_to_prep");
            return DW8_COMBAT_VERDICT_IN_PROGRESS;
        }

        default:
            return bot->status.verdict;
    }
}

void dw8_combat_bot_get_status(const dw8_combat_bot_t *bot,
                               dw8_combat_status_t *out_status) {
    if (!out_status) return;
    if (!bot) {
        memset(out_status, 0, sizeof(*out_status));
        return;
    }
    *out_status = bot->status;
}

size_t dw8_combat_bot_get_records(const dw8_combat_bot_t *bot,
                                  dw8_combat_soak_record_t *out_recs,
                                  size_t max_recs) {
    if (!bot) return 0u;
    size_t n = bot->record_count;
    if (out_recs && max_recs > 0u) {
        size_t cpy = (n < max_recs) ? n : max_recs;
        memcpy(out_recs, bot->records, cpy * sizeof(dw8_combat_soak_record_t));
    }
    return n;
}

int dw8_combat_bot_write_status_json(const dw8_combat_bot_t *bot,
                                     const char *json_path) {
    if (!bot || !json_path || !json_path[0]) return -1;
    FILE *fp = fopen(json_path, "wb");
    if (!fp) return -1;
    const dw8_combat_status_t *st = &bot->status;
    double max_rss = 0.0, max_hwm = 0.0, max_tp = -120.0;
    uint64_t total_clipped = 0ULL, total_nan = 0ULL;
    uint32_t max_draws = bot->battle_peak_draws;
    for (size_t i = 0u; i < bot->record_count; ++i) {
        if (bot->records[i].rss_mib > max_rss) max_rss = bot->records[i].rss_mib;
        if (bot->records[i].vhwm_mib > max_hwm) max_hwm = bot->records[i].vhwm_mib;
        if (bot->records[i].audio_true_peak_dbtp > max_tp) max_tp = bot->records[i].audio_true_peak_dbtp;
        total_clipped += bot->records[i].audio_clipped_samples;
        total_nan     += bot->records[i].skeleton_nan_count;
        if (bot->records[i].peak_draws > max_draws) max_draws = bot->records[i].peak_draws;
    }
    if (max_rss <= 0.0) {
        (void)dw8_combat_read_proc_rss_mib(&max_rss, &max_hwm);
    }
    fprintf(fp, "{\n");
    fprintf(fp, "  \"schema_version\": \"dw8-combat-status/v1\",\n");
    fprintf(fp, "  \"verdict\": \"%s\",\n", dw8_combat_verdict_name(st->verdict));
    fprintf(fp, "  \"phase\": \"%s\",\n", dw8_combat_phase_name(st->phase));
    fprintf(fp, "  \"target_battles\": %u,\n", st->target_battles);
    fprintf(fp, "  \"battles_completed\": %u,\n", st->battles_completed);
    fprintf(fp, "  \"current_battle_idx\": %u,\n", st->current_battle_idx);
    fprintf(fp, "  \"current_combat_frames\": %u,\n", st->current_combat_frames);
    fprintf(fp, "  \"cumulative_moves_executed\": %u,\n", st->cumulative_moves_executed);
    fprintf(fp, "  \"cumulative_moves_hex\": \"0x%06X\",\n", st->cumulative_moves_executed);
    fprintf(fp, "  \"all_21_moves_executed\": %s,\n",
            ((st->cumulative_moves_executed & DW8_COMBAT_MOVE_ALL_MASK) == DW8_COMBAT_MOVE_ALL_MASK)
                ? "true" : "false");
    fprintf(fp, "  \"force_victory_calls\": %u,\n", st->force_victory_calls);
    fprintf(fp, "  \"results_keys_injected\": %u,\n", st->results_keys_injected);
    fprintf(fp, "  \"rss_peak_mib\": %.3f,\n", isfinite(max_rss) ? max_rss : 0.0);
    fprintf(fp, "  \"vhwm_peak_mib\": %.3f,\n", isfinite(max_hwm) ? max_hwm : 0.0);
    fprintf(fp, "  \"audio_true_peak_dbtp\": %.3f,\n", isfinite(max_tp) ? max_tp : -120.0);
    fprintf(fp, "  \"audio_clipped_samples\": %llu,\n", (unsigned long long)total_clipped);
    fprintf(fp, "  \"skeleton_nan_count\": %llu,\n", (unsigned long long)total_nan);
    fprintf(fp, "  \"peak_draws\": %u,\n", max_draws);
    fprintf(fp, "  \"last_frame\": %u,\n", st->last_frame);
    fprintf(fp, "  \"last_ui_screen_hex\": \"0x%08X\",\n", st->last_ui_screen_id);
    fprintf(fp, "  \"last_battle_result_state\": %u,\n", st->last_battle_result_state);
    fprintf(fp, "  \"reason\": \"%s\"\n", st->reason);
    fprintf(fp, "}\n");
    return (fclose(fp) == 0) ? 0 : -1;
}

/* ============================================================================
 * 5. Global Host Runtime Singleton
 * ============================================================================ */

static dw8_combat_bot_t g_combat_bot;
static int              g_combat_env_checked = 0;
static int              g_combat_finalized = 0;
static int              g_combat_atexit_registered = 0;
static char             g_combat_sym_path_buf[1024] = "";
static char             g_combat_soak_path_buf[2048] = "";
static char             g_combat_status_path_buf[2048] = "";

static void combat_global_atexit_hook(void) {
    if (!dw8_combat_global_is_active() || g_combat_finalized) return;
    int rc = dw8_combat_global_finalize();
    if (rc != 0) {
        fflush(NULL);
        _Exit(rc);
    }
}

int dw8_combat_global_configure(const dw8_combat_config_t *cfg) {
    g_combat_env_checked = 1;
    g_combat_finalized = 0;
    if (!cfg || !cfg->enabled) {
        dw8_combat_bot_destroy(&g_combat_bot);
        memset(&g_combat_bot, 0, sizeof(g_combat_bot));
        return 0;
    }

    if (!g_combat_atexit_registered) {
        atexit(combat_global_atexit_hook);
        g_combat_atexit_registered = 1;
    }

    dw8_combat_config_t local_cfg = *cfg;
    if (cfg->symbols_json_path && cfg->symbols_json_path[0]) {
        snprintf(g_combat_sym_path_buf, sizeof(g_combat_sym_path_buf), "%s", cfg->symbols_json_path);
        local_cfg.symbols_json_path = g_combat_sym_path_buf;
    }
    if (cfg->rss_soak_jsonl_path && cfg->rss_soak_jsonl_path[0]) {
        snprintf(g_combat_soak_path_buf, sizeof(g_combat_soak_path_buf), "%s", cfg->rss_soak_jsonl_path);
        local_cfg.rss_soak_jsonl_path = g_combat_soak_path_buf;
    }
    if (cfg->status_json_path && cfg->status_json_path[0]) {
        snprintf(g_combat_status_path_buf, sizeof(g_combat_status_path_buf), "%s", cfg->status_json_path);
        local_cfg.status_json_path = g_combat_status_path_buf;
    }

    if (dw8_combat_bot_init(&g_combat_bot, &local_cfg, NULL) != 0) {
        return 2;
    }
    if (!g_combat_bot.symtab_loaded) {
        fprintf(stderr, "[combat-bot] ERROR: failed to load guest symbols JSON '%s'\n",
                local_cfg.symbols_json_path ? local_cfg.symbols_json_path : "<null>");
        dw8_combat_bot_destroy(&g_combat_bot);
        return 2;
    }

    if (g_combat_bot.cfg.soak_battles > 1u ||
        (local_cfg.rss_soak_jsonl_path && local_cfg.rss_soak_jsonl_path[0])) {
#if defined(__linux__)
        /* Prevent Linux khugepaged from collapsing partially MADV_DONTNEED-freed
         * 2 MiB chunks back into full 2 MiB THPs across multi-battle RSS measurement. */
        (void)prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
#endif
        if (dw8_combat_vk_enable_soak_mmap_shadows) {
            dw8_combat_vk_enable_soak_mmap_shadows(1);
        }
        dw8_combat_prefault_static_elf_pages(1);
    }

    fprintf(stderr,
            "[combat-bot] Initialized battles=%u combat_frames=%u soak_out='%s' symbols='%s'\n",
            g_combat_bot.cfg.soak_battles,
            g_combat_bot.cfg.combat_frames_per_battle,
            local_cfg.rss_soak_jsonl_path ? local_cfg.rss_soak_jsonl_path : "<none>",
            local_cfg.symbols_json_path);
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

int dw8_combat_global_configure_from_env(void) {
    if (g_combat_env_checked) return 0;
    g_combat_env_checked = 1;

    const char *env_on   = getenv("DW8_COMBAT_BOT");
    const char *env_sb   = getenv("DW8_SOAK_BATTLES");
    const char *env_out  = getenv("DW8_RSS_SOAK_OUT");
    int want_on = (env_on && env_on[0] && strcmp(env_on, "0") != 0) ||
                  (env_sb && env_sb[0]) ||
                  (env_out && env_out[0]);
    if (!want_on) return 0;

    dw8_combat_config_t cfg;
    dw8_combat_config_set_defaults(&cfg);
    cfg.enabled = 1;

    uint32_t tmp = 0u;
    if (env_parse_u32("DW8_COMBAT_FRAMES", &tmp) == 1)  cfg.combat_frames_per_battle = tmp;
    if (env_parse_u32("DW8_SOAK_BATTLES", &tmp) == 1)   cfg.soak_battles = tmp;
    if (env_parse_u32("DW8_RESULTS_TIMEOUT", &tmp) == 1) cfg.results_timeout_frames = tmp;
    const char *env_syms = getenv("DW8_GUEST_SYMBOLS");
    if (env_syms && env_syms[0]) cfg.symbols_json_path = env_syms;
    if (env_out && env_out[0])   cfg.rss_soak_jsonl_path = env_out;
    const char *env_st = getenv("DW8_COMBAT_STATUS_JSON");
    if (env_st && env_st[0])     cfg.status_json_path = env_st;

    return dw8_combat_global_configure(&cfg);
}

int dw8_combat_global_is_active(void) {
    return (g_combat_bot.initialized && g_combat_bot.cfg.enabled) ? 1 : 0;
}

void dw8_combat_global_on_tick(uint32_t frame) {
    if (!g_combat_env_checked) {
        if (dw8_combat_global_configure_from_env() != 0) {
            exit(2);
        }
    }
    if (!dw8_combat_global_is_active()) return;
#if defined(__GLIBC__)
    /* Trim startup PSO/SPIR-V compiler temporaries from sbrk [heap] on Frame 1 before
     * battle textures/buffers allocate, preventing >=8 KiB texture shadows from getting
     * placed inside coalesced startup [heap] holes. */
    static int s_startup_trimmed = 0;
    if (!s_startup_trimmed) {
        s_startup_trimmed = 1;
        (void)malloc_trim(0);
    }
#endif
    dw8_combat_verdict_t v = dw8_combat_bot_step(&g_combat_bot, frame);
    if (v == DW8_COMBAT_VERDICT_NAV_FAIL && g_combat_bot.cfg.strict_exit_on_fail) {
        int rc = dw8_combat_global_finalize();
        exit(rc != 0 ? rc : 3);
    }
}

void dw8_combat_global_get_status(dw8_combat_status_t *out_status) {
    dw8_combat_bot_get_status(&g_combat_bot, out_status);
}

int dw8_combat_global_finalize(void) {
    if (g_combat_finalized || !dw8_combat_global_is_active()) return 0;
    g_combat_finalized = 1;

    if (g_combat_bot.status.verdict == DW8_COMBAT_VERDICT_IN_PROGRESS) {
        dw8_combat_observation_t obs;
        memset(&obs, 0, sizeof(obs));
        obs.frame               = g_combat_bot.status.last_frame;
        obs.ui_screen_id        = g_combat_bot.status.last_ui_screen_id;
        obs.battle_result_state = g_combat_bot.status.last_battle_result_state;
        mark_combat_nav_fail(&g_combat_bot, &obs,
                             "host exited before completing target soak battles");
    }

    if (g_combat_bot.cfg.status_json_path && g_combat_bot.cfg.status_json_path[0]) {
        (void)dw8_combat_bot_write_status_json(&g_combat_bot, g_combat_bot.cfg.status_json_path);
    }

    fprintf(stderr,
            "[combat-bot] SUMMARY verdict=%s phase=%s battles=%u/%u moves=0x%06X "
            "fv_calls=%u results_keys=%u last_frame=%u reason=\"%s\"\n",
            dw8_combat_verdict_name(g_combat_bot.status.verdict),
            dw8_combat_phase_name(g_combat_bot.status.phase),
            g_combat_bot.status.battles_completed,
            g_combat_bot.status.target_battles,
            g_combat_bot.status.cumulative_moves_executed,
            g_combat_bot.status.force_victory_calls,
            g_combat_bot.status.results_keys_injected,
            g_combat_bot.status.last_frame,
            g_combat_bot.status.reason);

    if (g_combat_bot.status.verdict == DW8_COMBAT_VERDICT_NAV_FAIL &&
        g_combat_bot.cfg.strict_exit_on_fail) {
        return 3;
    }
    return 0;
}

void dw8_combat_global_shutdown(void) {
    (void)dw8_combat_global_finalize();
    if (dw8_combat_vk_enable_soak_mmap_shadows) {
        dw8_combat_vk_enable_soak_mmap_shadows(0);
    }
    dw8_combat_bot_destroy(&g_combat_bot);
    memset(&g_combat_bot, 0, sizeof(g_combat_bot));
    g_combat_env_checked = 0;
    g_combat_finalized = 0;
    g_combat_sym_path_buf[0] = '\0';
    g_combat_soak_path_buf[0] = '\0';
    g_combat_status_path_buf[0] = '\0';
}

#else
typedef int dw8_combat_bot_disabled_iso_c_tu_t;
#endif /* DW8_TEST_AUTOMATION */
