/*
 * tests/host_save_fixture_test.c
 *
 * Phase C M3.7 (WP-C6 / D-19 / D-20 / R-C03 / RT-C08 / RT-C09):
 * Double-blind unit & fault-injection test suite for:
 *   1. `tests/fixtures/unlocked_100pct_save.dat` two-layer codec (`L_009BD680`
 *      + `L_009B7450` + `L_00801C00`), `0x190227F0` magic, and 100% unlock bitmaps.
 *   2. Double-blind 1-byte tamper rejection across outer header, payload body,
 *      and trailing odd byte (`0xB7F48`), plus refusal to stage corrupt fixtures.
 *   3. `dw8_cheat_stage_save_fixture` strict `--writable-dir/dw8_save/...`
 *      path-isolation guard (rejecting NULL/empty dir, `..` traversal, protected
 *      `DW8_Canonical` / `game_dir` paths, and symlink escapes at every level).
 *   4. `dw8_cheat_*` CSV bitmask parser, `dw8_cheat_apply_prep_slots` (base + XL
 *      officers & weapons `0..81`), `invincible`, `inf_musou`, `inf_rage`,
 *      `one_hit_ko` (enemy -> 1 HP while P1 & allies stay untouched), and
 *      authentic `L_00901580` `force_victory()` (`battle_result_state` 6 -> 2).
 *   5. `steam_api_shim.c` 21/21 DLC + `316869E.bin` manifest probe verification
 *      (synthetic `res/<appid>e.bin` dir + real `DW8_Canonical` `.dpk` VFS mount).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/mem.h"
#include "../runtime/win32/archive_vfs.h"
#include "../runtime/win32/atomic_file.h"
#include "../runtime/win32/steam_dlc_table.h"
#include "../runtime/win32/win32_common.h"
#include "../host_pc/dw8_mem_scan.h"
#include "../host_pc/dw8_nav_bot.h"
#include "../host_pc/dw8_test_bot.h"

extern void     dw8_steam_reset(void);
extern uint32_t dw8_steam_get_installed_dlc_count(void);
extern int      dw8_steam_is_appid_installed(uint32_t app_id);

const dw8_func_entry_t g_dw8_lifted_funcs[] = { { 0u, NULL } };
const uint32_t         g_dw8_lifted_count   = 0u;

static int unlink_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
    (void)sb;
    (void)typeflag;
    (void)ftwbuf;
    return remove(fpath);
}

static void rm_rf_temp(const char *dir) {
    if (!dir || strncmp(dir, "/tmp/dw8_m37_", 13) != 0) return;
    (void)nftw(dir, unlink_cb, 32, FTW_DEPTH | FTW_PHYS);
}

static uint8_t *read_whole_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL);
    size_t got = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    assert(got == (size_t)sz);
    *out_len = got;
    return buf;
}

static uint32_t count_plain_u32_bits(const uint8_t *plain, size_t base_off, uint32_t bit_count) {
    uint32_t cnt = 0u;
    for (uint32_t b = 0u; b < bit_count; ++b) {
        size_t w_off = base_off + (size_t)(b / 32u) * 4u;
        uint32_t w = (uint32_t)plain[w_off] |
                     ((uint32_t)plain[w_off + 1u] << 8) |
                     ((uint32_t)plain[w_off + 2u] << 16) |
                     ((uint32_t)plain[w_off + 3u] << 24);
        if ((w >> (b & 31u)) & 1u) cnt++;
    }
    return cnt;
}

static void test_save_fixture_decrypt_and_100pct_unlocks(const char *fixture_path) {
    size_t raw_len = 0u;
    uint8_t *raw = read_whole_file(fixture_path, &raw_len);
    assert(raw_len == DW8_CHEAT_SAVE_PC_SIZE);

    uint32_t magic = 0u;
    assert(dw8_cheat_verify_save_blob(raw, raw_len, &magic) == 1);
    assert(magic == DW8_CHEAT_SAVE_MAGIC);

    uint8_t *plain = (uint8_t *)malloc(DW8_CHEAT_SAVE_PC_PLAIN_SIZE);
    assert(plain != NULL);
    size_t plain_len = 0u;
    magic = 0u;
    assert(dw8_cheat_decrypt_save_blob(raw, raw_len, plain, DW8_CHEAT_SAVE_PC_PLAIN_SIZE,
                                       &plain_len, &magic) == 0);
    assert(plain_len == DW8_CHEAT_SAVE_PC_PLAIN_SIZE);
    assert(magic == DW8_CHEAT_SAVE_MAGIC);

    /* 1. 82/82 playable officers unlocked, 0/18 NPC slots unlocked */
    uint32_t unlocked_playable = 0u;
    uint32_t unlocked_npc = 0u;
    for (uint32_t i = 0u; i < 100u; ++i) {
        size_t off = 0x007FC9u + (size_t)i * 0x48u;
        uint16_t f16 = (uint16_t)plain[off] | ((uint16_t)plain[off + 1u] << 8);
        if (f16 & 1u) {
            if (i < 82u) unlocked_playable++;
            else unlocked_npc++;
        }
    }
    assert(unlocked_playable == 82u);
    assert(unlocked_npc == 0u);

    /* 2. 600/600 master stage unlock bits + 903/903 cleared stages + 16/16 Story factions */
    uint32_t stage_bits = 0u;
    for (size_t i = 0x5B9u; i <= 0x603u; ++i) {
        uint8_t bv = plain[0x01F62Du + i];
        assert(bv == 0xFFu);
        stage_bits += 8u;
    }
    assert(stage_bits == 600u);

    uint32_t cleared_stages = 0u;
    for (uint32_t s = 0u; s < 903u; ++s) {
        size_t off = 0x009BE9u + (size_t)s * 0x0Cu;
        assert(plain[off + 2u] == 0xFFu); /* Stage BGM sentinel intact */
        if (plain[off + 8u] >= 1u && plain[off + 9u] >= 1u) {
            cleared_stages++;
        }
    }
    assert(cleared_stages == 903u);

    uint32_t fac_mask = (uint32_t)plain[0x01F62Du + 0x0F4u] |
                        ((uint32_t)plain[0x01F62Du + 0x0F5u] << 8);
    assert(fac_mask == 0xFFFFu);

    /* 3. 82/82 EX weapon categories owned + 2000/2000 Weapon Gallery bits */
    uint32_t ex_cats = 0u;
    for (uint32_t cat = 0u; cat < 82u; ++cat) {
        uint32_t slot = (cat < 77u) ? (cat * 3u) : (1000u + (cat - 77u) * 3u);
        if (plain[0x00E715u + (size_t)slot * 0x18u] & 1u) {
            ex_cats++;
        }
    }
    assert(ex_cats == 82u);
    assert(count_plain_u32_bits(plain, 0x0000F1u + 0x224u, 2000u) == 2000u);

    /* 4. 47/47 HD Gallery FMVs (82/82 movies) + 110/110 BGM + 600/600 Story Stage Tree bits */
    assert(count_plain_u32_bits(plain, 0x0000F1u + 0x8F0u, 47u) == 47u);
    assert(count_plain_u32_bits(plain, 0x0000F1u + 0x8F0u, 82u) == 82u);
    assert(count_plain_u32_bits(plain, 0x0000F1u + 0x870u, 110u) == 110u);
    assert(count_plain_u32_bits(plain, 0x0000F1u + 0x32Cu, 600u) == 600u);

    free(plain);
    free(raw);
    printf("[PASS] test_save_fixture_decrypt_and_100pct_unlocks\n");
}

static void test_double_blind_1byte_tamper_rejection(const char *fixture_path) {
    size_t raw_len = 0u;
    uint8_t *raw = read_whole_file(fixture_path, &raw_len);

    static const size_t k_probe_offsets[] = {
        0u,                          /* outer_csum16 LSB */
        1u,                          /* outer_csum16 MSB */
        2u,                          /* outer_key16 LSB */
        3u,                          /* outer_key16 MSB */
        4u,                          /* encrypted magic dword */
        0x000150u,                   /* Gallery payload */
        0x008010u,                   /* Officer table payload */
        0x00E900u,                   /* Weapon inventory payload */
        0x01FBF0u,                   /* Stage unlock bitmap payload */
        DW8_CHEAT_SAVE_PC_SIZE - 2u, /* Last byte in outer u16 word-sum */
        DW8_CHEAT_SAVE_PC_SIZE - 1u  /* Trailing odd byte (inner_csum8 ^ k8) */
    };

    for (size_t i = 0u; i < sizeof(k_probe_offsets) / sizeof(k_probe_offsets[0]); ++i) {
        size_t off = k_probe_offsets[i];
        assert(off < raw_len);
        raw[off] ^= 0x01u;
        uint32_t magic = 0u;
        assert(dw8_cheat_verify_save_blob(raw, raw_len, &magic) == 0);
        assert(dw8_cheat_decrypt_save_blob(raw, raw_len, NULL, 0u, NULL, &magic) == -EBADMSG);
        raw[off] ^= 0x01u;
    }

    /* Confirm restoral still passes, and truncated/oversized lengths fail */
    assert(dw8_cheat_verify_save_blob(raw, raw_len, NULL) == 1);
    assert(dw8_cheat_verify_save_blob(raw, raw_len - 1u, NULL) == 0);
    assert(dw8_cheat_verify_save_blob(raw, 4u, NULL) == 0);
    assert(dw8_cheat_verify_save_blob(NULL, raw_len, NULL) == 0);

    free(raw);
    printf("[PASS] test_double_blind_1byte_tamper_rejection (11/11 1-byte flips rejected)\n");
}

static void test_stage_save_fixture_isolation_and_atomic_write(const char *fixture_path) {
    char root_tpl[] = "/tmp/dw8_m37_stage_XXXXXX";
    char *root = mkdtemp(root_tpl);
    assert(root != NULL);

    char valid_wdir[PATH_MAX];
    char outside_dir[PATH_MAX];
    char staged_path[PATH_MAX];
    snprintf(valid_wdir, sizeof(valid_wdir), "%s/wdir_clean", root);
    snprintf(outside_dir, sizeof(outside_dir), "%s/outside_secret", root);
    assert(mkdir(outside_dir, 0755) == 0);

    /* 1. Positive control: valid staging via atomic_file.h */
    memset(staged_path, 0, sizeof(staged_path));
    assert(dw8_cheat_stage_save_fixture(valid_wdir, fixture_path,
                                        staged_path, sizeof(staged_path)) == 0);
    assert(strstr(staged_path, "/wdir_clean/dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata/save.dat") != NULL);

    size_t staged_len = 0u;
    uint8_t *staged_raw = read_whole_file(staged_path, &staged_len);
    assert(staged_len == DW8_CHEAT_SAVE_PC_SIZE);
    assert(dw8_cheat_verify_save_blob(staged_raw, staged_len, NULL) == 1);
    free(staged_raw);

    /* 2. Fault: NULL / empty writable_dir rejected */
    assert(dw8_cheat_stage_save_fixture(NULL, fixture_path, NULL, 0u) == -EINVAL);
    assert(dw8_cheat_stage_save_fixture("", fixture_path, NULL, 0u) == -EINVAL);

    /* 3. Fault: `..` path traversal rejected */
    char dotdot_wdir[PATH_MAX];
    snprintf(dotdot_wdir, sizeof(dotdot_wdir), "%s/wdir_clean/../outside_secret", root);
    assert(dw8_cheat_stage_save_fixture(dotdot_wdir, fixture_path, NULL, 0u) == -EACCES);

    /* 4. Fault: protected DW8_Canonical / game_dir / root paths rejected */
    assert(dw8_cheat_stage_save_fixture("/", fixture_path, NULL, 0u) == -EACCES);
    assert(dw8_cheat_stage_save_fixture("/tmp", fixture_path, NULL, 0u) == -EACCES);
    char fake_canon[PATH_MAX];
    snprintf(fake_canon, sizeof(fake_canon), "%s/DW8_Canonical", root);
    assert(mkdir(fake_canon, 0755) == 0);
    assert(dw8_cheat_stage_save_fixture(fake_canon, fixture_path, NULL, 0u) == -EACCES);

    char fake_gamedir[PATH_MAX];
    snprintf(fake_gamedir, sizeof(fake_gamedir), "%s/fake_game_root", root);
    assert(mkdir(fake_gamedir, 0755) == 0);
    dw8_win32_set_game_dir(fake_gamedir);
    assert(dw8_cheat_stage_save_fixture(fake_gamedir, fixture_path, NULL, 0u) == -EACCES);

    /* 5. Fault: symlink escape on writable_dir root rejected */
    char sym_wdir[PATH_MAX];
    snprintf(sym_wdir, sizeof(sym_wdir), "%s/sym_wdir", root);
    assert(symlink(outside_dir, sym_wdir) == 0);
    assert(dw8_cheat_stage_save_fixture(sym_wdir, fixture_path, NULL, 0u) == -ELOOP);

    /* 6. Fault: symlink escape inside <writable_dir>/dw8_save rejected */
    char sub_sym_wdir[PATH_MAX];
    char sub_sym_save[PATH_MAX];
    snprintf(sub_sym_wdir, sizeof(sub_sym_wdir), "%s/wdir_sub_sym", root);
    assert(mkdir(sub_sym_wdir, 0755) == 0);
    snprintf(sub_sym_save, sizeof(sub_sym_save), "%s/dw8_save", sub_sym_wdir);
    assert(symlink(outside_dir, sub_sym_save) == 0);
    assert(dw8_cheat_stage_save_fixture(sub_sym_wdir, fixture_path, NULL, 0u) == -ELOOP);

    /* 7. Fault: 1-byte tampered save fixture refused before touching target */
    size_t orig_len = 0u;
    uint8_t *tampered = read_whole_file(fixture_path, &orig_len);
    tampered[0x1234u] ^= 0x80u;
    char corrupt_fixture[PATH_MAX];
    snprintf(corrupt_fixture, sizeof(corrupt_fixture), "%s/corrupt_save.dat", root);
    FILE *cfp = fopen(corrupt_fixture, "wb");
    assert(cfp != NULL);
    assert(fwrite(tampered, 1u, orig_len, cfp) == orig_len);
    fclose(cfp);
    free(tampered);

    char wdir_for_corrupt[PATH_MAX];
    snprintf(wdir_for_corrupt, sizeof(wdir_for_corrupt), "%s/wdir_corrupt", root);
    assert(dw8_cheat_stage_save_fixture(wdir_for_corrupt, corrupt_fixture, NULL, 0u) == -EBADMSG);

    char should_not_exist[PATH_MAX];
    snprintf(should_not_exist, sizeof(should_not_exist),
             "%s/dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata/save.dat", wdir_for_corrupt);
    struct stat st;
    assert(stat(should_not_exist, &st) != 0);

    rm_rf_temp(root);
    printf("[PASS] test_stage_save_fixture_isolation_and_atomic_write\n");
}

static void test_cheat_hooks_and_force_victory(const char *symbols_json_path) {
    dw8_cheat_reset();

    uint32_t mask = 0u;
    assert(dw8_cheat_parse_mask("", &mask) == 0 && mask == DW8_CHEAT_NONE);
    assert(dw8_cheat_parse_mask("none", &mask) == 0 && mask == DW8_CHEAT_NONE);
    assert(dw8_cheat_parse_mask("invincible, inf_musou, inf_rage, one_hit_ko, force_victory", &mask) == 0);
    assert(mask == (DW8_CHEAT_INVINCIBLE | DW8_CHEAT_INF_MUSOU | DW8_CHEAT_INF_RAGE |
                    DW8_CHEAT_ONE_HIT_KO | DW8_CHEAT_FORCE_VICTORY));
    assert(dw8_cheat_parse_mask("invincible,inf_musou_rage", &mask) == 0);
    assert(mask == (DW8_CHEAT_INVINCIBLE | DW8_CHEAT_INF_MUSOU | DW8_CHEAT_INF_RAGE));
    assert(dw8_cheat_parse_mask("invincible,unknown_cheat", &mask) != 0);

    /* Commit synthetic guest .data/.bss [0x00AA0000, 0x00C40000) and heap structures */
    assert(dw8_mem_commit(0x00AA0000u, 0x001A0000u, PROT_READ | PROT_WRITE) == 0);

    uint32_t off_tbl_va = dw8_heap_alloc(100u * 0xE8u, 1);
    uint32_t wpn_inv_va = dw8_heap_alloc(1200u * 0x34u, 1);
    uint32_t c8_va      = dw8_heap_alloc(0x10E50u + 20u * 0x268u, 1);
    uint32_t m_base_va  = dw8_heap_alloc(0x400u, 1);
    uint32_t dd8_va     = dw8_heap_alloc(0x18000u, 1);
    uint32_t world_va   = dw8_heap_alloc(0x100u, 1);
    assert(off_tbl_va && wpn_inv_va && c8_va && m_base_va && dd8_va && world_va);

    wr32(0x00AAEF44u, off_tbl_va);
    wr32(0x00AAEFB0u, wpn_inv_va);
    wr32(0x00AAEDC8u, c8_va);
    wr32(0x00AAEDCCu, m_base_va);
    wr32(0x00AAEDD8u, dd8_va);
    wr32(0x00AAEDE0u, 0x00ABB770u);

    /* Mark base weapon 27 (slot 81) and XL weapons 77 (slot 1000) & 81 (slot 1012) owned */
    wr32(wpn_inv_va + 81u * 0x34u, 1u);
    wr32(wpn_inv_va + 1000u * 0x34u, 1u);
    wr32(wpn_inv_va + 1012u * 0x34u, 1u);

    /* Test dw8_cheat_apply_prep_slots with XL officer 81 (Lu Lingqi) & XL/base weapons 81,27 */
    dw8_mem_scan_symbol_table_t symtab;
    dw8_mem_scan_symtab_init(&symtab);
    assert(dw8_mem_scan_import_symbols_json(&symtab, symbols_json_path) == 0);

    dw8_nav_prep_targets_t prep;
    memset(&prep, 0, sizeof(prep));
    prep.has_stage_id = 1;    prep.stage_id = 360u;
    prep.has_officer_id = 1;  prep.officer_id = 81u;
    prep.has_weapon_0 = 1;    prep.weapon_id_0 = 81u;
    prep.has_weapon_1 = 1;    prep.weapon_id_1 = 27u;
    prep.has_difficulty = 1;  prep.difficulty = 3u;
    assert(dw8_cheat_apply_prep_slots(&symtab, &prep) == 1);
    assert(rd16(0x00C3953Au) == 360u);
    assert(rd16(0x00C39532u) == 81u);
    assert(rd16(off_tbl_va + 81u * 0xE8u + 0x84u) == 1012u); /* XL weapon 81 -> slot 1012 */
    assert(rd16(off_tbl_va + 81u * 0xE8u + 0x86u) == 81u);   /* Base weapon 27 -> slot 81 */
    assert(rd16(0x00C3953Eu) == 3u);
    assert(rd32(0x00AAD2E0u) == 3u);

    /* Before active battle (battle_result_state == 0), force_victory() must NOT fire */
    wr32(0x00AAEEF4u, 0u);
    wr32(0x00ABB7B0u, 0u);
    assert(dw8_cheat_force_victory() == 0);

    /* Setup active 3D battle: P1 = unit[2] (force=0, army=0), Ally = unit[5] (force=1, army=0),
     * Live Enemy = unit[10] (force=2, army=1), Dead Enemy = unit[11] (force=2, army=1, dead=0x02) */
    wr32(world_va + 0x08u, world_va); /* non-null collision_mgr */
    wr32(0x00AAEEF4u, world_va);
    wr32(0x00ABB7B0u, 6u);
    wr32(m_base_va + 0x110u, 2u);    /* P1 unit index = 2 */
    wr8(m_base_va + 0x2A8u, 0u);     /* cur musou stocks = 0 */
    wr8(m_base_va + 0x2A9u, 3u);     /* max musou stocks = 3 */
    wr32(m_base_va + 0x2ACu, 15u);   /* cur musou = 15 */
    wr32(m_base_va + 0x2B0u, 600u);  /* max musou = 600 */
    wr32(m_base_va + 0x2B4u, 20u);   /* cur rage = 20 */

    /* Force table: force 0 -> army 0, force 1 -> army 0 (allied), force 2 -> army 1 (enemy) */
    wr32(c8_va + 0x4B0u + 0u * 0x110u + 0x40u, 0u);
    wr32(c8_va + 0x4B0u + 1u * 0x110u + 0x40u, 0u);
    wr32(c8_va + 0x4B0u + 2u * 0x110u + 0x40u, 1u);

    /* P1 unit[2] */
    uint32_t u_p1 = c8_va + 0x10E50u + 2u * 0x268u;
    wr32(u_p1 + 0x3Cu, 120u);
    wr32(u_p1 + 0x40u, 1000u);
    wr32(u_p1 + 0x44u, 0u);
    wr8(u_p1 + 0x50u, 0u);

    /* Allied commander unit[5] */
    uint32_t u_ally = c8_va + 0x10E50u + 5u * 0x268u;
    wr32(u_ally + 0x3Cu, 950u);
    wr32(u_ally + 0x40u, 1000u);
    wr32(u_ally + 0x44u, 1u);
    wr8(u_ally + 0x50u, 0u);

    /* Live enemy officer unit[10] with scripted HP floor 400 */
    uint32_t u_enemy = c8_va + 0x10E50u + 10u * 0x268u;
    wr32(u_enemy + 0x24u, 400u);
    wr32(u_enemy + 0x3Cu, 900u);
    wr32(u_enemy + 0x40u, 1000u);
    wr32(u_enemy + 0x44u, 2u);
    wr8(u_enemy + 0x50u, 0u);

    /* Already-dead enemy unit[11] */
    uint32_t u_dead = c8_va + 0x10E50u + 11u * 0x268u;
    wr32(u_dead + 0x3Cu, 333u);
    wr32(u_dead + 0x40u, 1000u);
    wr32(u_dead + 0x44u, 2u);
    wr8(u_dead + 0x50u, 0x02u);

    dw8_cheat_set_mask(DW8_CHEAT_INVINCIBLE | DW8_CHEAT_INF_MUSOU |
                       DW8_CHEAT_INF_RAGE | DW8_CHEAT_ONE_HIT_KO);
    dw8_cheat_set_force_victory_frame(100u);

    /* Run 15 active battle frames ending at frame 100 -> cheats apply & force_victory fires */
    for (uint32_t f = 86u; f <= 100u; ++f) {
        dw8_cheat_tick(f);
    }

    assert(rd32(u_p1 + 0x3Cu) == 1000u);     /* invincible: P1 HP restored to max */
    assert(rd32(m_base_va + 0x2ACu) == 600u);/* inf_musou: Musou gauge == max */
    assert(rd8(m_base_va + 0x2A8u) == 3u);   /* inf_musou: Musou stocks == max */
    assert(rd32(m_base_va + 0x2B4u) == 100u);/* inf_rage: Rage == 100 */
    assert(rd32(u_ally + 0x3Cu) == 950u);    /* one_hit_ko: Allied commander UNTOUCHED */
    assert(rd32(u_enemy + 0x3Cu) == 1u);     /* one_hit_ko: Live enemy dropped to 1 HP */
    assert(rd32(u_enemy + 0x24u) == 1u);     /* one_hit_ko: Enemy HP floor clamped to 1 */
    assert(rd32(u_dead + 0x3Cu) == 333u);    /* one_hit_ko: Dead enemy UNTOUCHED */

    /* force_victory() L_00901580 verification */
    assert(rd32(0x00ABB7B0u) == 2u);
    assert((rd32(0x00ABB770u + 0x08u) & 0x8u) != 0u);
    assert(rd32(dd8_va + 0x173C8u) == 1u);

    dw8_cheat_stats_t st;
    dw8_cheat_get_stats(&st);
    assert(st.force_victory_triggered == 1);
    assert(st.force_victory_trigger_frame == 100u);
    assert(st.battle_state_saw_active_6 == 1);
    assert(st.battle_state_saw_victory_2 == 1);
    assert(st.one_hit_ko_units_dropped == 1u);

    printf("[PASS] test_cheat_hooks_and_force_victory\n");
}

static void touch_empty_file(const char *path) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    fputc(0x42, fp);
    fclose(fp);
}

static void test_steam_21_dlc_and_316869e_manifest_probe(void) {
    char root_tpl[] = "/tmp/dw8_m37_dlc_XXXXXX";
    char *root = mkdtemp(root_tpl);
    assert(root != NULL);

    char res_dir[PATH_MAX];
    snprintf(res_dir, sizeof(res_dir), "%s/res", root);
    assert(mkdir(res_dir, 0755) == 0);

    /* Create lowercase payload sentinel + appid-named manifests (incl. 316869e.bin, NO 955E.bin!) */
    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/d00000e.bin", res_dir);
    touch_empty_file(fpath);

    for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
        const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
        assert(e != NULL);
        snprintf(fpath, sizeof(fpath), "%s/%ue.bin", res_dir, e->appid);
        touch_empty_file(fpath);
    }

    unsetenv("DW8_DISABLE_DLC");
    dw8_archive_unmount();
    dw8_win32_set_game_dir(root);
    dw8_steam_reset();

    assert(dw8_steam_get_installed_dlc_count() == 21u);
    assert(dw8_steam_is_appid_installed(316869u) == 1);
    for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
        const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
        assert(dw8_steam_is_appid_installed(e->appid) == 1);
        if (e->legacy_alias != 0u) {
            assert(dw8_steam_is_appid_installed(e->legacy_alias) == 1);
        }
    }
    assert(dw8_steam_is_appid_installed(999999u) == 0);

    rm_rf_temp(root);

    /* If authoritative ~/workspace/DW8_Canonical is mounted on this host, verify live .dpk VFS too */
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char canon_dir[PATH_MAX];
        char canon_exe[PATH_MAX];
        snprintf(canon_dir, sizeof(canon_dir), "%s/workspace/DW8_Canonical", home);
        snprintf(canon_exe, sizeof(canon_exe), "%s/Launch.exe", canon_dir);
        struct stat cst;
        if (stat(canon_exe, &cst) == 0) {
            dw8_archive_unmount();
            dw8_win32_set_game_dir(canon_dir);
            dw8_steam_reset();
            assert(dw8_steam_get_installed_dlc_count() == 21u);
            assert(dw8_steam_is_appid_installed(316869u) == 1);
            for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
                const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
                assert(dw8_steam_is_appid_installed(e->appid) == 1);
            }
            dw8_archive_unmount();
            printf("[PASS] test_steam_21_dlc_and_316869e_manifest_probe (synthetic + live DW8_Canonical .dpk 21/21)\n");
            return;
        }
    }
    printf("[PASS] test_steam_21_dlc_and_316869e_manifest_probe (synthetic 21/21)\n");
}

int main(int argc, char **argv) {
    const char *fixture_arg = (argc > 1) ? argv[1] : "tests/fixtures/unlocked_100pct_save.dat";
    const char *symbols_arg = (argc > 2) ? argv[2] : "tests/fixtures/dw8_guest_symbols.json";

    char fixture_abs[PATH_MAX];
    char symbols_abs[PATH_MAX];
    assert(realpath(fixture_arg, fixture_abs) != NULL);
    assert(realpath(symbols_arg, symbols_abs) != NULL);

    assert(dw8_mem_init() == 0);
    dw8_x28_ensure_base();

    test_save_fixture_decrypt_and_100pct_unlocks(fixture_abs);
    test_double_blind_1byte_tamper_rejection(fixture_abs);
    test_stage_save_fixture_isolation_and_atomic_write(fixture_abs);
    test_cheat_hooks_and_force_victory(symbols_abs);
    test_steam_21_dlc_and_316869e_manifest_probe();

    dw8_cheat_reset();
    dw8_mem_shutdown();
    printf("[ALL PASS] host_save_fixture_test completed with 0 errors.\n");
    return 0;
}
