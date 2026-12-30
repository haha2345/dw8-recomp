/*
 * host_pc/dw8_test_bot.h
 *
 * Phase C M3.7 (WP-C6 / D-19 / D-20 / R-C03 / RT-C08 / RT-C09):
 * Host-only save.dat two-layer codec verifier, isolated atomic save-fixture
 * staging (`atomic_file.h` strictly under `--writable-dir/dw8_save/...`),
 * pre-battle preparation slot direct write helper, and deterministic in-battle
 * cheat / `force_victory()` bot hooks (`DW8_BOT_CHEATS`).
 *
 * CRITICAL RT-C08:
 *   - 100% physically isolated from `libdw8_runtime*`, `m1..m4`, `PGO_*`,
 *     and all Android builds (`DW8_TEST_AUTOMATION` hard-locked to 0 on Android).
 *   - Every exported symbol uses the mandatory `dw8_cheat_` prefix.
 */
#ifndef DW8_TEST_BOT_H
#define DW8_TEST_BOT_H

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include <stddef.h>
#include <stdint.h>
#include "dw8_mem_scan.h"
#include "dw8_nav_bot.h"

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(DW8_TEST_BOT_IMPLEMENTATION) && (defined(__GNUC__) || defined(__clang__))
#define DW8_CHEAT_API __attribute__((weak))
#else
#define DW8_CHEAT_API
#endif

/* Empirically verified Launch.exe PC save.dat codec constants */
#define DW8_CHEAT_SAVE_MAGIC             0x190227F0u
#define DW8_CHEAT_SAVE_PC_PLAIN_SIZE     0x000B7F44u /* 753,476 B */
#define DW8_CHEAT_SAVE_PC_INNER_SIZE     0x000B7F45u /* 753,477 B (plain + 1B inner_csum8) */
#define DW8_CHEAT_SAVE_PC_SIZE           0x000B7F49u /* 753,481 B (4B outer hdr + inner) */
#define DW8_CHEAT_SAVE_COMPACT_PLAIN_SZ  0x000A28A7u /* 665,767 B ([+0x44]==1 variant) */
#define DW8_CHEAT_SAVE_COMPACT_SIZE      0x000A28ABu /* 665,771 B (4B outer hdr + body) */

/* DW8_BOT_CHEATS bitmask flags */
#define DW8_CHEAT_NONE                   0u
#define DW8_CHEAT_INVINCIBLE             (1u << 0)
#define DW8_CHEAT_INF_MUSOU              (1u << 1)
#define DW8_CHEAT_INF_RAGE               (1u << 2)
#define DW8_CHEAT_ONE_HIT_KO             (1u << 3)
#define DW8_CHEAT_FORCE_VICTORY          (1u << 4)

typedef struct dw8_cheat_stats {
    uint32_t cheat_mask;
    uint32_t force_victory_target_frame;
    uint32_t ticks_total;
    uint32_t ticks_in_active_battle;
    uint32_t invincible_clamp_ticks;
    uint32_t inf_musou_clamp_ticks;
    uint32_t inf_rage_clamp_ticks;
    uint32_t one_hit_ko_units_dropped;
    uint32_t last_player_hp;
    uint32_t last_player_max_hp;
    uint32_t last_player_musou;
    uint32_t last_player_max_musou;
    uint32_t last_player_rage;
    uint32_t last_battle_result_state;
    int      battle_state_saw_active_6;
    int      battle_state_saw_victory_2;
    int      force_victory_triggered;
    uint32_t force_victory_trigger_frame;
    uint32_t victory_observed_frame;
} dw8_cheat_stats_t;

/* Save codec & double-blind L_009BD680 + L_00801C00 checksum verification */
DW8_CHEAT_API int dw8_cheat_decrypt_save_blob(const uint8_t *enc,
                                              size_t enc_len,
                                              uint8_t *out_plain,
                                              size_t out_cap,
                                              size_t *out_plain_len,
                                              uint32_t *out_magic);

DW8_CHEAT_API int dw8_cheat_verify_save_blob(const uint8_t *enc,
                                             size_t enc_len,
                                             uint32_t *out_magic);

/*
 * Stage a verified save.dat fixture via atomic_file.h (`DW8_ATOMIC_CRITICAL_DATA`)
 * STRICTLY into `<writable_dir>/dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata/save.dat`.
 * Refuses NULL/empty writable_dir, `..` traversal, symlinks, protected asset dirs,
 * or corrupt save blobs. Returns 0 on success, negative -errno on error.
 */
DW8_CHEAT_API int dw8_cheat_stage_save_fixture(const char *writable_dir,
                                               const char *fixture_path,
                                               char *out_staged_path,
                                               size_t out_cap);

/* DW8_BOT_CHEATS CSV parsing & configuration */
DW8_CHEAT_API int      dw8_cheat_parse_mask(const char *csv, uint32_t *out_mask);
DW8_CHEAT_API void     dw8_cheat_reset(void);
DW8_CHEAT_API void     dw8_cheat_set_mask(uint32_t mask);
DW8_CHEAT_API uint32_t dw8_cheat_get_mask(void);
DW8_CHEAT_API void     dw8_cheat_set_force_victory_frame(uint32_t frame);
DW8_CHEAT_API uint32_t dw8_cheat_get_force_victory_frame(void);
DW8_CHEAT_API void     dw8_cheat_set_oracle_dump_frame(uint32_t frame);
DW8_CHEAT_API void     dw8_cheat_set_proof_json_path(const char *path);
DW8_CHEAT_API int      dw8_cheat_init_from_env_and_cli(const char *cli_cheats_csv,
                                                       int cli_has_fv_frame,
                                                       uint32_t cli_fv_frame);

/* Direct pre-battle preparation slot injector (supports all 82 base + XL officers & weapons) */
DW8_CHEAT_API int dw8_cheat_apply_prep_slots(const dw8_mem_scan_symbol_table_t *symtab,
                                             const dw8_nav_prep_targets_t *targets);

/* Authentic L_00901580 in-battle Victory transition (`battle_result_state` 6 -> 2) */
DW8_CHEAT_API int  dw8_cheat_force_victory(void);

/* Per-frame cheat tick & live proof JSON export */
DW8_CHEAT_API void dw8_cheat_tick(uint32_t frame);
DW8_CHEAT_API void dw8_cheat_get_stats(dw8_cheat_stats_t *out_stats);
DW8_CHEAT_API int  dw8_cheat_write_proof_json(const char *json_path);
DW8_CHEAT_API void dw8_cheat_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_TEST_BOT_H */
