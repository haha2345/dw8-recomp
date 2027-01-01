/*
 * host_pc/dw8_test_bot.c
 *
 * Phase C M3.7 (WP-C6 / D-19 / D-20 / R-C03 / RT-C08 / RT-C09):
 * Host-only save.dat two-layer codec verifier, isolated atomic save-fixture
 * staging (`atomic_file.h` strictly under `--writable-dir/dw8_save/...`),
 * pre-battle preparation slot direct write helper, and deterministic in-battle
 * cheat / `force_victory()` bot hooks (`DW8_BOT_CHEATS`).
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds and runtime
 * archives; active ONLY when compiled with -DDW8_TEST_AUTOMATION=1.
 * Every exported symbol uses the mandatory `dw8_cheat_` prefix.
 */
#define _GNU_SOURCE
#define DW8_TEST_BOT_IMPLEMENTATION 1

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include "dw8_test_bot.h"
#include "../runtime/win32/atomic_file.h"
#include "../runtime/win32/win32_common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Optional weak Steam DLC & DirectShow hooks */
__attribute__((weak)) extern uint32_t dw8_steam_get_installed_dlc_count(void);
__attribute__((weak)) extern int      dw8_steam_is_appid_installed(uint32_t app_id);
__attribute__((weak)) extern int      dw8_dshow_is_playing(void);

/* Verified Launch.exe (ImageBase=0x00400000, no ASLR) guest VAs & offsets */
#define DW8_CHEAT_BATTLE_UNIT_MGR_PTR_VA  0x00AAEDC8u
#define DW8_CHEAT_PLAYER_CTRL_PTR_VA      0x00AAEDCCu
#define DW8_CHEAT_BATTLE_FLOW_PTR_VA      0x00AAEDD8u
#define DW8_CHEAT_BATTLE_RES_BASE_PTR_VA  0x00AAEDE0u
#define DW8_CHEAT_BATTLE_RES_FALLBACK_VA  0x00ABB770u
#define DW8_CHEAT_BATTLE_RESULT_STATE_VA  0x00ABB7B0u
#define DW8_CHEAT_WORLD_MGR_PTR_VA        0x00AAEEF4u

#define DW8_CHEAT_SAVE_MGR_PTR_VA         0x00AAEFB8u
#define DW8_CHEAT_OFFICER_TBL_PTR_VA      0x00AAEF44u
#define DW8_CHEAT_STAGE_TBL_PTR_VA        0x00AAEF48u
#define DW8_CHEAT_GALLERY_PTR_VA          0x00AAEF5Cu
#define DW8_CHEAT_DISPLAY_OPT_PTR_VA      0x00AAEF68u
#define DW8_CHEAT_PROGRESS_PTR_VA         0x00AAEF78u
#define DW8_CHEAT_WPN_INV_PTR_VA          0x00AAEFB0u

#define DW8_CHEAT_UNIT_ARRAY_OFF          0x00010E50u
#define DW8_CHEAT_UNIT_STRIDE             0x00000268u
#define DW8_CHEAT_MAX_BATTLE_UNITS        600u
#define DW8_CHEAT_FORCE_ARRAY_OFF         0x000004B0u
#define DW8_CHEAT_FORCE_STRIDE            0x00000110u
#define DW8_CHEAT_MAX_FORCES              0xFAu

#define DW8_CHEAT_OFFICER_STRIDE          0xE8u
#define DW8_CHEAT_STAGE_STRIDE            0x2Cu
#define DW8_CHEAT_WPN_INV_STRIDE          0x34u
#define DW8_CHEAT_PLAYABLE_OFFICERS       82u
#define DW8_CHEAT_TOTAL_STAGES            903u
#define DW8_CHEAT_TOTAL_WPN_SLOTS         2605u

#define DW8_CHEAT_SAVEDATA_REL_DIR        "dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata"

static uint32_t          g_cheat_mask = DW8_CHEAT_NONE;
static uint32_t          g_force_victory_frame = 0u;
static uint32_t          g_oracle_dump_frame = 0u;
static uint32_t          g_active_battle_streak = 0u;
static dw8_cheat_stats_t g_stats;
static char              g_proof_json_path[4096] = "";
static int               g_atexit_installed = 0;
static int               g_proof_flushed_on_shutdown = 0;

static void cheat_atexit_hook(void) {
    if (!g_proof_flushed_on_shutdown && g_proof_json_path[0]) {
        g_proof_flushed_on_shutdown = 1;
        (void)dw8_cheat_write_proof_json(g_proof_json_path);
    }
}

/* ============================================================================
 * 1. Save.dat Two-Layer Codec (`L_009BD680` + `L_009B7450` + `L_00801C00`)
 * ============================================================================ */

static uint16_t compute_l_009b7450_csum16(const uint8_t *buf, size_t len) {
    uint32_t acc = 0u;
    size_t words = len / 2u;
    for (size_t i = 0u; i < words; ++i) {
        uint16_t w = (uint16_t)buf[i * 2u] | ((uint16_t)buf[i * 2u + 1u] << 8);
        acc += (uint32_t)w;
    }
    return (uint16_t)(acc & 0xFFFFu);
}

static void outer_xor_l_009bd680(uint8_t *buf, size_t len, uint16_t key16) {
    size_t n_dwords = len / 4u;
    uint32_t k32 = (uint32_t)key16;
    for (size_t i = 0u; i < n_dwords; ++i) {
        k32 = k32 * 0x5B1A7851u + 0xCE4Eu;
        k32 = k32 * 0x5B1A7851u + 0xCE4Eu;
        size_t off = i * 4u;
        uint32_t v = (uint32_t)buf[off] |
                     ((uint32_t)buf[off + 1u] << 8) |
                     ((uint32_t)buf[off + 2u] << 16) |
                     ((uint32_t)buf[off + 3u] << 24);
        v ^= k32;
        buf[off]      = (uint8_t)(v & 0xFFu);
        buf[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
        buf[off + 2u] = (uint8_t)((v >> 16) & 0xFFu);
        buf[off + 3u] = (uint8_t)((v >> 24) & 0xFFu);
    }

    uint8_t k8 = (uint8_t)(key16 & 0xFFu);
    for (size_t off = n_dwords * 4u; off < len; ++off) {
        k8 = (uint8_t)((uint8_t)(k8 * 0x51u) + 0x4Eu);
        k8 = (uint8_t)((uint8_t)(k8 * 0x51u) + 0x4Eu);
        buf[off] ^= k8;
    }
}

static int inner_decrypt_l_00801c00(uint8_t *buf, size_t inner_len) {
    if (inner_len != DW8_CHEAT_SAVE_PC_INNER_SIZE) return 0;
    uint8_t expected_csum8 = buf[inner_len - 1u];
    uint32_t state = 0x13100200u;
    uint32_t sum8 = 0u;
    size_t body_len = inner_len - 1u;
    for (size_t i = 0u; i < body_len; ++i) {
        state = state * 0x41C64E6Du + 0x3039u;
        uint8_t plain_b = (uint8_t)(buf[i] ^ (uint8_t)((state >> 16) & 0xFFu));
        buf[i] = plain_b;
        sum8 += (uint32_t)plain_b;
    }
    return ((uint8_t)(sum8 & 0xFFu) == expected_csum8) ? 1 : 0;
}

int dw8_cheat_decrypt_save_blob(const uint8_t *enc,
                                size_t enc_len,
                                uint8_t *out_plain,
                                size_t out_cap,
                                size_t *out_plain_len,
                                uint32_t *out_magic) {
    if (!enc) return -EINVAL;
    if (enc_len != DW8_CHEAT_SAVE_PC_SIZE && enc_len != DW8_CHEAT_SAVE_COMPACT_SIZE) {
        return -EINVAL;
    }

    size_t outer_body_len = enc_len - 4u;
    size_t plain_len = (enc_len == DW8_CHEAT_SAVE_PC_SIZE)
                           ? DW8_CHEAT_SAVE_PC_PLAIN_SIZE
                           : DW8_CHEAT_SAVE_COMPACT_PLAIN_SZ;
    if (out_plain && out_cap < plain_len) {
        return -ENOSPC;
    }

    uint16_t expected_csum16 = (uint16_t)enc[0] | ((uint16_t)enc[1] << 8);
    uint16_t outer_key16     = (uint16_t)enc[2] | ((uint16_t)enc[3] << 8);

    uint8_t *work = (uint8_t *)malloc(outer_body_len);
    if (!work) return -ENOMEM;
    memcpy(work, enc + 4u, outer_body_len);

    outer_xor_l_009bd680(work, outer_body_len, outer_key16);
    uint16_t actual_csum16 = compute_l_009b7450_csum16(work, outer_body_len);
    if (actual_csum16 != expected_csum16) {
        free(work);
        return -EBADMSG;
    }

    if (enc_len == DW8_CHEAT_SAVE_PC_SIZE) {
        if (!inner_decrypt_l_00801c00(work, outer_body_len)) {
            free(work);
            return -EBADMSG;
        }
    }

    uint32_t magic = (uint32_t)work[0] |
                     ((uint32_t)work[1] << 8) |
                     ((uint32_t)work[2] << 16) |
                     ((uint32_t)work[3] << 24);
    if (out_magic) *out_magic = magic;
    if (magic != DW8_CHEAT_SAVE_MAGIC) {
        free(work);
        return -EBADMSG;
    }

    if (out_plain) {
        memcpy(out_plain, work, plain_len);
    }
    if (out_plain_len) {
        *out_plain_len = plain_len;
    }
    free(work);
    return 0;
}

int dw8_cheat_verify_save_blob(const uint8_t *enc,
                               size_t enc_len,
                               uint32_t *out_magic) {
    return (dw8_cheat_decrypt_save_blob(enc, enc_len, NULL, 0u, NULL, out_magic) == 0) ? 1 : 0;
}

/* ============================================================================
 * 2. Isolated Save-Fixture Staging via `atomic_file.h` (`D-19`)
 * ============================================================================ */

static int path_has_dotdot_segment(const char *p) {
    if (!p) return 1;
    const char *cur = p;
    while (*cur) {
        while (*cur == '/') cur++;
        const char *seg = cur;
        while (*cur && *cur != '/') cur++;
        size_t len = (size_t)(cur - seg);
        if (len == 2u && seg[0] == '.' && seg[1] == '.') {
            return 1;
        }
    }
    return 0;
}

static int path_is_protected_asset_or_personal_dir(const char *real_path) {
    if (!real_path || !real_path[0]) return 1;
    if (strcmp(real_path, "/") == 0 ||
        strcmp(real_path, "/tmp") == 0 ||
        strcmp(real_path, "/var/tmp") == 0 ||
        strcmp(real_path, "/home") == 0 ||
        strcmp(real_path, "/mnt") == 0 ||
        strcmp(real_path, "/sdcard") == 0) {
        return 1;
    }
    if (strstr(real_path, "DW8_Canonical") != NULL ||
        strstr(real_path, "DW8_Backups") != NULL ||
        strstr(real_path, "/sdcard/DW8") != NULL) {
        return 1;
    }
    const char *home = getenv("HOME");
    if (home && home[0] && strcmp(real_path, home) == 0) {
        return 1;
    }
    const char *game_dir = dw8_win32_get_game_dir();
    if (game_dir && game_dir[0] && strcmp(game_dir, ".") != 0) {
        char real_game[PATH_MAX];
        if (realpath(game_dir, real_game)) {
            size_t gl = strlen(real_game);
            if (strncmp(real_path, real_game, gl) == 0 &&
                (real_path[gl] == '\0' || real_path[gl] == '/')) {
                return 1;
            }
        }
    }
    return 0;
}

static int ensure_dir_no_symlink(const char *dir_path) {
    struct stat st;
    if (lstat(dir_path, &st) == 0) {
        if (S_ISLNK(st.st_mode)) return -ELOOP;
        if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
        return 0;
    }
    if (errno != ENOENT) return -errno;
    if (mkdir(dir_path, 0755) != 0 && errno != EEXIST) {
        return -errno;
    }
    if (lstat(dir_path, &st) != 0) return -errno;
    if (S_ISLNK(st.st_mode)) return -ELOOP;
    if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
    return 0;
}

int dw8_cheat_stage_save_fixture(const char *writable_dir,
                                 const char *fixture_path,
                                 char *out_staged_path,
                                 size_t out_cap) {
    if (!writable_dir || !writable_dir[0] || !fixture_path || !fixture_path[0]) {
        return -EINVAL;
    }
    if (path_has_dotdot_segment(writable_dir)) {
        return -EACCES;
    }

    /* Check leaf before realpath so a symlinked writable_dir root cannot escape */
    struct stat wst;
    if (lstat(writable_dir, &wst) == 0) {
        if (S_ISLNK(wst.st_mode)) return -ELOOP;
        if (!S_ISDIR(wst.st_mode)) return -ENOTDIR;
    } else if (errno == ENOENT) {
        char parent_buf[PATH_MAX];
        if (strlen(writable_dir) >= sizeof(parent_buf)) return -ENAMETOOLONG;
        snprintf(parent_buf, sizeof(parent_buf), "%s", writable_dir);
        size_t plen = strlen(parent_buf);
        while (plen > 1u && parent_buf[plen - 1u] == '/') parent_buf[--plen] = '\0';
        char *slash = strrchr(parent_buf, '/');
        const char *parent_ref = ".";
        if (slash) {
            if (slash == parent_buf) {
                parent_buf[1] = '\0';
            } else {
                *slash = '\0';
            }
            parent_ref = parent_buf;
        }
        char real_parent[PATH_MAX];
        if (!realpath(parent_ref, real_parent)) return -errno;
        if (mkdir(writable_dir, 0755) != 0 && errno != EEXIST) return -errno;
        if (lstat(writable_dir, &wst) != 0) return -errno;
        if (S_ISLNK(wst.st_mode)) return -ELOOP;
        if (!S_ISDIR(wst.st_mode)) return -ENOTDIR;
    } else {
        return -errno;
    }

    char real_wdir[PATH_MAX];
    if (!realpath(writable_dir, real_wdir)) {
        return -errno;
    }
    if (path_is_protected_asset_or_personal_dir(real_wdir)) {
        return -EACCES;
    }

    /* Create & verify every directory level under <real_wdir>/dw8_save/... without symlinks */
    static const char *const k_subdirs[] = {
        "dw8_save",
        "dw8_save/TecmoKoei",
        "dw8_save/TecmoKoei/Shin Sangokumusou 7 TC",
        DW8_CHEAT_SAVEDATA_REL_DIR
    };
    char sub_path[PATH_MAX];
    for (size_t i = 0u; i < sizeof(k_subdirs) / sizeof(k_subdirs[0]); ++i) {
        int n = snprintf(sub_path, sizeof(sub_path), "%s/%s", real_wdir, k_subdirs[i]);
        if (n < 0 || (size_t)n >= sizeof(sub_path)) return -ENAMETOOLONG;
        int drc = ensure_dir_no_symlink(sub_path);
        if (drc != 0) return drc;
    }

    char real_savedata[PATH_MAX];
    if (!realpath(sub_path, real_savedata)) {
        return -errno;
    }
    char expected_prefix[PATH_MAX];
    int pn = snprintf(expected_prefix, sizeof(expected_prefix), "%s/dw8_save/", real_wdir);
    if (pn < 0 || (size_t)pn >= sizeof(expected_prefix)) return -ENAMETOOLONG;
    if (strncmp(real_savedata, expected_prefix, (size_t)pn) != 0) {
        return -EACCES;
    }

    char target_save[PATH_MAX];
    int tn = snprintf(target_save, sizeof(target_save), "%s/save.dat", real_savedata);
    if (tn < 0 || (size_t)tn >= sizeof(target_save)) return -ENAMETOOLONG;

    struct stat tst;
    if (lstat(target_save, &tst) == 0 && S_ISLNK(tst.st_mode)) {
        return -ELOOP;
    }

    /* Read and cryptographically validate fixture blob before staging */
    FILE *fp = fopen(fixture_path, "rb");
    if (!fp) return -errno;
    if (fseek(fp, 0, SEEK_END) != 0) {
        int err = -errno;
        fclose(fp);
        return err;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || (size_t)fsz > 4u * 1024u * 1024u) {
        fclose(fp);
        return -EINVAL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        int err = -errno;
        fclose(fp);
        return err;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) {
        fclose(fp);
        return -ENOMEM;
    }
    size_t got = fread(buf, 1u, (size_t)fsz, fp);
    fclose(fp);
    if (got != (size_t)fsz) {
        free(buf);
        return -EIO;
    }

    uint32_t magic = 0u;
    if (!dw8_cheat_verify_save_blob(buf, got, &magic)) {
        free(buf);
        return -EBADMSG;
    }

    int wrc = dw8_atomic_write_file(target_save, buf, got, DW8_ATOMIC_CRITICAL_DATA);
    free(buf);
    if (wrc != 0) {
        return wrc;
    }

    if (out_staged_path && out_cap > 0u) {
        snprintf(out_staged_path, out_cap, "%s", target_save);
    }
    fprintf(stderr,
            "[test-bot] Staged verified save fixture (%zu B, magic=0x%08X) -> %s\n",
            got, magic, target_save);
    return 0;
}

/* ============================================================================
 * 3. Cheat Mask Parsing & Configuration
 * ============================================================================ */

int dw8_cheat_parse_mask(const char *csv, uint32_t *out_mask) {
    if (!out_mask) return -1;
    *out_mask = DW8_CHEAT_NONE;
    if (!csv || !csv[0]) return 0;

    uint32_t mask = DW8_CHEAT_NONE;
    const char *p = csv;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) p++;
        size_t len = (size_t)(p - tok);
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p && *p != ',') return -1;

        if (len == 4u && strncasecmp(tok, "none", 4u) == 0) {
            /* explicit no-op */
        } else if (len == 10u && strncasecmp(tok, "invincible", 10u) == 0) {
            mask |= DW8_CHEAT_INVINCIBLE;
        } else if (len == 9u && strncasecmp(tok, "inf_musou", 9u) == 0) {
            mask |= DW8_CHEAT_INF_MUSOU;
        } else if (len == 8u && strncasecmp(tok, "inf_rage", 8u) == 0) {
            mask |= DW8_CHEAT_INF_RAGE;
        } else if (len == 14u && strncasecmp(tok, "inf_musou_rage", 14u) == 0) {
            mask |= (DW8_CHEAT_INF_MUSOU | DW8_CHEAT_INF_RAGE);
        } else if (len == 10u && strncasecmp(tok, "one_hit_ko", 10u) == 0) {
            mask |= DW8_CHEAT_ONE_HIT_KO;
        } else if (len == 13u && strncasecmp(tok, "force_victory", 13u) == 0) {
            mask |= DW8_CHEAT_FORCE_VICTORY;
        } else {
            return -1;
        }
    }
    *out_mask = mask;
    return 0;
}

void dw8_cheat_reset(void) {
    g_cheat_mask = DW8_CHEAT_NONE;
    g_force_victory_frame = 0u;
    g_oracle_dump_frame = 0u;
    g_active_battle_streak = 0u;
    memset(&g_stats, 0, sizeof(g_stats));
    g_proof_json_path[0] = '\0';
    g_proof_flushed_on_shutdown = 0;
}

void dw8_cheat_set_mask(uint32_t mask) {
    g_cheat_mask = mask;
    g_stats.cheat_mask = mask;
}

uint32_t dw8_cheat_get_mask(void) {
    return g_cheat_mask;
}

void dw8_cheat_set_force_victory_frame(uint32_t frame) {
    g_force_victory_frame = frame;
    g_stats.force_victory_target_frame = frame;
}

uint32_t dw8_cheat_get_force_victory_frame(void) {
    return g_force_victory_frame;
}

void dw8_cheat_set_oracle_dump_frame(uint32_t frame) {
    g_oracle_dump_frame = frame;
}

void dw8_cheat_set_proof_json_path(const char *path) {
    if (!path || !path[0]) {
        g_proof_json_path[0] = '\0';
        return;
    }
    snprintf(g_proof_json_path, sizeof(g_proof_json_path), "%s", path);
}

int dw8_cheat_init_from_env_and_cli(const char *cli_cheats_csv,
                                    int cli_has_fv_frame,
                                    uint32_t cli_fv_frame) {
    const char *csv = (cli_cheats_csv && cli_cheats_csv[0])
                          ? cli_cheats_csv
                          : getenv("DW8_BOT_CHEATS");
    uint32_t mask = DW8_CHEAT_NONE;
    if (csv && csv[0]) {
        if (dw8_cheat_parse_mask(csv, &mask) != 0) {
            fprintf(stderr, "[test-bot] ERROR: invalid DW8_BOT_CHEATS / --bot-cheats '%s'\n", csv);
            return -1;
        }
    }
    dw8_cheat_set_mask(mask);

    uint32_t fv_frame = 0u;
    if (cli_has_fv_frame) {
        fv_frame = cli_fv_frame;
    } else {
        const char *env_fv = getenv("DW8_FORCE_VICTORY_FRAME");
        if (env_fv && env_fv[0]) {
            char *endp = NULL;
            errno = 0;
            unsigned long v = strtoul(env_fv, &endp, 0);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "[test-bot] ERROR: invalid DW8_FORCE_VICTORY_FRAME '%s'\n", env_fv);
                return -1;
            }
            fv_frame = (uint32_t)v;
        }
    }
    dw8_cheat_set_force_victory_frame(fv_frame);

    const char *env_proof = getenv("DW8_CHEAT_PROOF_JSON");
    if (env_proof && env_proof[0] && !g_proof_json_path[0]) {
        dw8_cheat_set_proof_json_path(env_proof);
    }
    g_proof_flushed_on_shutdown = 0;
    if (!g_atexit_installed) {
        g_atexit_installed = 1;
        atexit(cheat_atexit_hook);
    }

    if (mask != DW8_CHEAT_NONE || fv_frame > 0u) {
        fprintf(stderr,
                "[test-bot] Configured cheats: mask=0x%02X force_victory_frame=%u\n",
                mask, fv_frame);
    }
    return 0;
}

/* ============================================================================
 * 4. Pre-Battle Preparation Slot Direct Injector (`D-20` / `RT-C09`)
 * ============================================================================ */

static int symtab_read(const dw8_mem_scan_symbol_table_t *symtab,
                       const char *name,
                       uint32_t *out_val) {
    const dw8_guest_symbol_t *s = dw8_mem_scan_symtab_find(symtab, name);
    if (!s) return 0;
    return dw8_mem_scan_read_symbol(s, out_val);
}

static int symtab_write_verified(const dw8_mem_scan_symbol_table_t *symtab,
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

static int safe_write_u16_verified(uint32_t va, uint16_t val) {
    if (!dw8_mem_scan_safe_write(va, 2u, (uint32_t)val)) return 0;
    uint32_t rd = 0u;
    if (!dw8_mem_scan_safe_read(va, 2u, &rd)) return 0;
    return ((uint16_t)(rd & 0xFFFFu) == val) ? 1 : 0;
}

static uint16_t resolve_canonical_weapon_inv_slot(const dw8_mem_scan_symbol_table_t *symtab,
                                                  uint32_t canonical_weapon_id) {
    uint32_t inv_base = 0u;
    if (symtab_read(symtab, "weapon_inventory_ptr", &inv_base) && inv_base != 0u &&
        canonical_weapon_id < DW8_CHEAT_PLAYABLE_OFFICERS) {
        /* Base weapon categories 0..76 live at slots 0..228; XL 77..81 live at 1000..1012 */
        uint32_t cand_slots[2];
        size_t n_cands = 0u;
        if (canonical_weapon_id >= 77u) {
            cand_slots[n_cands++] = 1000u + (canonical_weapon_id - 77u) * 3u;
        }
        cand_slots[n_cands++] = canonical_weapon_id * 3u;
        for (size_t i = 0u; i < n_cands; ++i) {
            uint32_t flags = 0u;
            uint32_t slot_va = inv_base + cand_slots[i] * DW8_CHEAT_WPN_INV_STRIDE;
            if (dw8_mem_scan_safe_read(slot_va, 4u, &flags) && (flags & 1u) != 0u) {
                return (uint16_t)cand_slots[i];
            }
        }
    }
    return (uint16_t)(canonical_weapon_id & 0xFFFFu);
}

int dw8_cheat_apply_prep_slots(const dw8_mem_scan_symbol_table_t *symtab,
                               const dw8_nav_prep_targets_t *targets) {
    const char *zc = getenv("DW8_ZERO_CHEAT_ENFORCE");
    if (zc && zc[0] != '\0' && strcmp(zc, "0") != 0) {
        fprintf(stderr, "[zero_cheat] FATAL: dw8_cheat_apply_prep_slots forbidden\n");
        fflush(stderr);
        _exit(4);
    }
    if (!symtab || !targets) return 0;

    if (targets->has_stage_id) {
        if (!symtab_write_verified(symtab, "selected_stage_id", targets->stage_id)) {
            return 0;
        }
        (void)symtab_write_verified(symtab, "free_prep_stage_slot", targets->stage_id);
    }

    uint32_t eff_officer = 0u;
    if (targets->has_officer_id) {
        if (!symtab_write_verified(symtab, "selected_officer_id", targets->officer_id)) {
            return 0;
        }
        eff_officer = targets->officer_id;
    } else {
        (void)symtab_read(symtab, "selected_officer_id", &eff_officer);
    }

    for (int slot_idx = 0; slot_idx < 2; ++slot_idx) {
        int has_wpn = (slot_idx == 0) ? targets->has_weapon_0 : targets->has_weapon_1;
        uint32_t wpn_id = (slot_idx == 0) ? targets->weapon_id_0 : targets->weapon_id_1;
        if (!has_wpn) continue;

        uint32_t off_tbl = 0u;
        if (symtab_read(symtab, "officer_table_ptr", &off_tbl) && off_tbl != 0u &&
            eff_officer < DW8_CHEAT_PLAYABLE_OFFICERS) {
            uint16_t inv_slot = resolve_canonical_weapon_inv_slot(symtab, wpn_id);
            uint32_t rec_va = off_tbl + eff_officer * DW8_CHEAT_OFFICER_STRIDE;
            uint32_t primary_off = (slot_idx == 0) ? 0x84u : 0x86u;
            uint32_t mirror_off  = (slot_idx == 0) ? 0xD0u : 0xD2u;
            if (!safe_write_u16_verified(rec_va + primary_off, inv_slot)) return 0;
            (void)safe_write_u16_verified(rec_va + mirror_off, inv_slot);
        } else {
            const char *sname = (slot_idx == 0) ? "selected_weapon_id_0" : "selected_weapon_id_1";
            if (!symtab_write_verified(symtab, sname, wpn_id)) return 0;
        }
    }

    if (targets->has_difficulty) {
        if (!symtab_write_verified(symtab, "selected_difficulty", targets->difficulty)) {
            return 0;
        }
        (void)symtab_write_verified(symtab, "free_prep_difficulty", targets->difficulty);
    }
    return 1;
}

/* ============================================================================
 * 5. In-Battle Cheats & Authentic `L_00901580` `force_victory()` Transition
 * ============================================================================ */

__attribute__((weak)) extern void __real_L_00901580(CPU *c);

/* Host-only DW8_TEST_AUTOMATION defeat guard for `--bot-cheats invincible`:
 * In Free Mode patrol across arbitrary officer/stage pairings, off-screen allied
 * commanders or scripted escape/timer events can fire battle outcome opcode 0x136
 * (`L_00901580`, `[desc+4] != 2`) before the Combat Bot finishes its 900-960 frame
 * moveset cycle. While `DW8_CHEAT_INVINCIBLE` is active, ignore non-victory outcome
 * signals (`[desc+4] != 2`) so active combat continues cleanly until `force_victory()`
 * (or natural victory `[desc+4] == 2`). */
__attribute__((used)) void __wrap_L_00901580(CPU *c) {
    if ((g_cheat_mask & DW8_CHEAT_INVINCIBLE) != 0u && !g_stats.force_victory_triggered) {
        uint32_t desc_va = 0u, outcome = 0xFFFFFFFFu;
        if (dw8_mem_scan_safe_read(c->esp + 4u, 4u, &desc_va)) {
            if (desc_va == 0u) {
                c->esp += 8u;
                return;
            }
            if (desc_va >= 0x10000u &&
                dw8_mem_scan_safe_read(desc_va + 4u, 4u, &outcome) &&
                outcome != 2u) {
                c->esp += 8u;
                return;
            }
        }
    }
    if ((uintptr_t)__real_L_00901580 != 0u) {
        __real_L_00901580(c);
    }
}

int dw8_cheat_force_victory(void) {
    const char *zc = getenv("DW8_ZERO_CHEAT_ENFORCE");
    if (zc && zc[0] != '\0' && strcmp(zc, "0") != 0) {
        fprintf(stderr, "[zero_cheat] FATAL: dw8_cheat_force_victory forbidden\n");
        fflush(stderr);
        _exit(4);
    }
    uint32_t world_va = 0u, col_va = 0u;
    uint32_t bstate = 0u;
    uint32_t c8 = 0u, m_base = 0u, dd8 = 0u;
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_WORLD_MGR_PTR_VA, 4u, &world_va) || world_va == 0u) {
        return 0;
    }
    if (!dw8_mem_scan_safe_read(world_va + 0x08u, 4u, &col_va) || col_va == 0u) {
        return 0;
    }
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_UNIT_MGR_PTR_VA, 4u, &c8) || c8 == 0u) {
        return 0;
    }
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_PLAYER_CTRL_PTR_VA, 4u, &m_base) || m_base == 0u) {
        return 0;
    }
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_RESULT_STATE_VA, 4u, &bstate) || bstate != 6u) {
        return 0;
    }
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_FLOW_PTR_VA, 4u, &dd8) || dd8 == 0u) {
        return 0;
    }

    uint32_t res_base = 0u;
    if (!dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_RES_BASE_PTR_VA, 4u, &res_base) || res_base == 0u) {
        res_base = DW8_CHEAT_BATTLE_RES_FALLBACK_VA;
    }

    /* Exact L_00901580 victory signal:
     *   1) [res_base + 0x08] |= 0x8
     *   2) [res_base + 0x40]  = 2  (0x00ABB7B0 = 2 Victory)
     *   3) [dd8 + 0x173C8]    = 1  (battle loop exit -> Victory / Battle Results screen) */
    uint32_t flags = 0u;
    if (dw8_mem_scan_safe_read(res_base + 0x08u, 4u, &flags)) {
        (void)dw8_mem_scan_safe_write(res_base + 0x08u, 4u, flags | 0x8u);
    }
    if (!dw8_mem_scan_safe_write(res_base + 0x40u, 4u, 2u)) {
        return 0;
    }
    if (res_base + 0x40u != DW8_CHEAT_BATTLE_RESULT_STATE_VA) {
        (void)dw8_mem_scan_safe_write(DW8_CHEAT_BATTLE_RESULT_STATE_VA, 4u, 2u);
    }
    if (!dw8_mem_scan_safe_write(dd8 + 0x173C8u, 4u, 1u)) {
        return 0;
    }

    g_stats.force_victory_triggered = 1;
    g_stats.battle_state_saw_victory_2 = 1;
    g_stats.last_battle_result_state = 2u;
    return 1;
}

static void cheat_unpin_dxvk_lavapipe_threads_if_needed(uint32_t frame) {
#if defined(__linux__)
    static int s_is_dxvk_keep = -1;
    if (s_is_dxvk_keep < 0) {
        const char *e = getenv("DW8_DXVK_KEEP_GUEST_SIZE");
        s_is_dxvk_keep = (e && e[0] == '1') ? 1 : 0;
    }
    if (s_is_dxvk_keep <= 0) return;
    if (frame > 5u && (frame % 10u) != 1u) return;

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu <= 1) ncpu = 16;
    if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;
    cpu_set_t full_set;
    CPU_ZERO(&full_set);
    for (long c = 0; c < ncpu; ++c) {
        CPU_SET((int)c, &full_set);
    }
    DIR *td = opendir("/proc/self/task");
    if (!td) {
        (void)sched_setaffinity(0, sizeof(full_set), &full_set);
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(td)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t tid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (tid > 0) {
            (void)sched_setaffinity(tid, sizeof(full_set), &full_set);
        }
    }
    closedir(td);
#else
    (void)frame;
#endif
}

void dw8_cheat_tick(uint32_t frame) {
    g_stats.ticks_total++;
    cheat_unpin_dxvk_lavapipe_threads_if_needed(frame);

    uint32_t bstate = 0u;
    uint32_t world_va = 0u, col_va = 0u;
    uint32_t c8 = 0u, m_base = 0u, dd8 = 0u;
    int has_bstate = dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_RESULT_STATE_VA, 4u, &bstate);
    int has_world  = dw8_mem_scan_safe_read(DW8_CHEAT_WORLD_MGR_PTR_VA, 4u, &world_va) && (world_va != 0u);
    int has_col    = has_world && dw8_mem_scan_safe_read(world_va + 0x08u, 4u, &col_va) && (col_va != 0u);
    int has_c8     = dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_UNIT_MGR_PTR_VA, 4u, &c8) && (c8 != 0u);
    int has_m      = dw8_mem_scan_safe_read(DW8_CHEAT_PLAYER_CTRL_PTR_VA, 4u, &m_base) && (m_base != 0u);
    int has_dd8    = dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_FLOW_PTR_VA, 4u, &dd8) && (dd8 != 0u);
    int in_active_battle = (has_bstate && bstate == 6u && has_col && has_c8 && has_m && has_dd8);

    if (has_bstate) {
        g_stats.last_battle_result_state = bstate;
        if (in_active_battle) {
            g_stats.battle_state_saw_active_6 = 1;
            g_stats.ticks_in_active_battle++;
            g_active_battle_streak++;
        } else {
            if (bstate == 2u && g_stats.battle_state_saw_active_6) {
                g_stats.battle_state_saw_victory_2 = 1;
                if (g_stats.victory_observed_frame == 0u) {
                    g_stats.victory_observed_frame = frame;
                }
            }
            g_active_battle_streak = 0u;
        }
    }

    static int s_uncapped_fps = -1;
    if (s_uncapped_fps < 0) {
        const char *u = getenv("DW8_BOT_UNCAPPED_FPS");
        s_uncapped_fps = (u && u[0] == '1') ? 1 : 0;
    }
    int on_battle_loading_2d = 0;
    int is_screen_a15634 = 0;
    {
        uint32_t ui_mgr = 0u, ctrl = 0u, vtbl = 0u;
        if (dw8_mem_scan_safe_read(0x00AC20BCu, 4u, &ui_mgr) && ui_mgr != 0u &&
            dw8_mem_scan_safe_read(ui_mgr + 0x755Cu, 4u, &ctrl)) {
            if (ctrl != 0u && dw8_mem_scan_safe_read(ctrl, 4u, &vtbl) && vtbl == 0x00A15634u) {
                is_screen_a15634 = 1;
            }
            if (!in_active_battle && !g_stats.force_victory_triggered && g_oracle_dump_frame == 0u) {
                if (is_screen_a15634 ||
                    (ctrl == 0u && frame >= 600u && !(dw8_dshow_is_playing && dw8_dshow_is_playing()))) {
                    on_battle_loading_2d = 1;
                }
            }
        }
    }
    if (s_uncapped_fps > 0 && !on_battle_loading_2d &&
        (g_oracle_dump_frame == 0u || frame > g_oracle_dump_frame)) {
        /* Zero app_ctx.last_qpc at 0x00AC2088 + 0x4A8 = 0x00AC2530..0x00AC2534
         * passed to L_005C90A0 at 0x0077EC34 so non-oracle bot runs render 100%
         * of frames without sleeping 16.6ms/frame. */
        uint32_t last_lo = 0u;
        if (dw8_mem_scan_safe_read(0x00AC2530u, 4u, &last_lo)) {
            (void)dw8_mem_scan_safe_write(0x00AC2530u, 4u, 0u);
            (void)dw8_mem_scan_safe_write(0x00AC2534u, 4u, 0u);
        }
    }

    if (g_cheat_mask == DW8_CHEAT_NONE && g_force_victory_frame == 0u) {
        return;
    }

    /* Keep Launch.exe Display Settings (0x00AAEF68, L_00679070 / L_0094CF90)
     * Minimap (+0xC0 = 2 Hide), Overhead Enemy Life Gauges (+0xC1 = 1 Hide),
     * Overhead Affinity Icons (+0xC2 = 1 Hide), and active-battle 2D HUD bit
     * (0x00800000 on *(u32*)0x00AAEDE0 / 0x00ABB770, L_004011B0 / L_0094E5C0)
     * disabled identically on vk_adreno and DXVK during bot runs so 100% of the
     * 3D world geometry, characters, lighting, and shadows are compared cleanly
     * without unoccluded UI_2D floating nameplate mismatches. */
    if (g_cheat_mask != DW8_CHEAT_NONE) {
        uint32_t disp_opt_va = 0u;
        if (dw8_mem_scan_safe_read(DW8_CHEAT_DISPLAY_OPT_PTR_VA, 4u, &disp_opt_va) &&
            disp_opt_va != 0u) {
            uint32_t map_opt = 0u, life_gauge_opt = 0u, affinity_opt = 0u;
            if (dw8_mem_scan_safe_read(disp_opt_va + 0xC0u, 1u, &map_opt) &&
                map_opt != 2u) {
                (void)dw8_mem_scan_safe_write(disp_opt_va + 0xC0u, 1u, 2u);
            }
            if (dw8_mem_scan_safe_read(disp_opt_va + 0xC1u, 1u, &life_gauge_opt) &&
                life_gauge_opt != 1u) {
                (void)dw8_mem_scan_safe_write(disp_opt_va + 0xC1u, 1u, 1u);
            }
            if (dw8_mem_scan_safe_read(disp_opt_va + 0xC2u, 1u, &affinity_opt) &&
                affinity_opt != 1u) {
                (void)dw8_mem_scan_safe_write(disp_opt_va + 0xC2u, 1u, 1u);
            }
        }
        uint32_t res_base = 0u;
        if (!dw8_mem_scan_safe_read(DW8_CHEAT_BATTLE_RES_BASE_PTR_VA, 4u, &res_base) ||
            res_base == 0u) {
            res_base = DW8_CHEAT_BATTLE_RES_FALLBACK_VA;
        }
        uint32_t ui_flags = 0u;
        if (dw8_mem_scan_safe_read(res_base, 4u, &ui_flags)) {
            int in_dump_window = (g_oracle_dump_frame > 0u &&
                                  frame + 2u >= g_oracle_dump_frame &&
                                  frame <= g_oracle_dump_frame + 1u);
            if ((ui_flags & 0x00800000u) == 0u &&
                in_active_battle && !g_stats.force_victory_triggered && in_dump_window) {
                (void)dw8_mem_scan_safe_write(res_base, 4u, ui_flags | 0x00800000u);
            } else if ((ui_flags & 0x00800000u) != 0u &&
                       !(in_active_battle && !g_stats.force_victory_triggered && in_dump_window)) {
                (void)dw8_mem_scan_safe_write(res_base, 4u, ui_flags & ~0x00800000u);
            }
        }
        /* During 1200p DXVK 1:1 oracle runs (g_oracle_dump_frame > 0), pace pre-battle
         * 3D stage loading frames (395..dump_f) so fast GPU vk_adreno and CPU Lavapipe
         * DXVK complete async background LINKDATA decompression on the exact same guest
         * frame, and re-anchor Launch.exe's writable primary LCG (0x00AAF1B4) deterministically
         * at the start of each pre-dump frame so async loader threads cannot desync
         * Free Mode weather, soldier spawn poses, or torch flame phases. */
        if (g_oracle_dump_frame > 0u && frame <= g_oracle_dump_frame) {
            if (((!in_active_battle && !has_col) || is_screen_a15634) &&
                frame >= 315u && frame <= 765u) {
                usleep(12000);
            }
            uint32_t det_rng = 0xC0DEC0DEu ^ (frame * 0x9E3779B9u);
            if (det_rng == 0u) det_rng = 1u;
            uint32_t cur_rng = 0u;
            if (dw8_mem_scan_safe_read(0x00AAF1B4u, 4u, &cur_rng)) {
                (void)dw8_mem_scan_safe_write(0x00AAF1B4u, 4u, det_rng);
            }
        } else if (on_battle_loading_2d) {
            /* Yield CPU & /dev/dxg submission queue while background thread decompresses 3D stage */
            usleep(25000);
        }
    }

    if (!in_active_battle) {
        return;
    }

    uint32_t p1_idx = 0u;
    int p1_idx_valid = 0;
    if (has_m) {
        uint32_t raw_idx = 0u;
        if (dw8_mem_scan_safe_read(m_base + 0x110u, 4u, &raw_idx) &&
            raw_idx < DW8_CHEAT_MAX_BATTLE_UNITS) {
            p1_idx = raw_idx;
            p1_idx_valid = 1;
        }
    }

    /* 1. invincible: keep player HP == max_hp, and once 3D battle is fully active
     *    (after 2D loading controller 0x00A15634 has closed and 3D draws are live),
     *    restore allied unit cur_hp (+0x3C) if damaged < 75% so allied commanders
     *    never die off-screen during combat soak. */
    if ((g_cheat_mask & DW8_CHEAT_INVINCIBLE) && has_c8) {
        uint32_t unit_va = c8 + DW8_CHEAT_UNIT_ARRAY_OFF + p1_idx * DW8_CHEAT_UNIT_STRIDE;
        uint32_t cur_hp = 0u, max_hp = 0u;
        if (dw8_mem_scan_safe_read(unit_va + 0x40u, 4u, &max_hp) &&
            max_hp >= 1u && max_hp <= 500000u &&
            dw8_mem_scan_safe_read(unit_va + 0x3Cu, 4u, &cur_hp)) {
            if (cur_hp != max_hp) {
                (void)dw8_mem_scan_safe_write(unit_va + 0x3Cu, 4u, max_hp);
            }
            g_stats.last_player_hp = max_hp;
            g_stats.last_player_max_hp = max_hp;
            g_stats.invincible_clamp_ticks++;
        }
        uint32_t ui_mgr_chk = 0u, ctrl_chk = 1u;
        if (dw8_mem_scan_safe_read(0x00AC20BCu, 4u, &ui_mgr_chk) && ui_mgr_chk != 0u) {
            (void)dw8_mem_scan_safe_read(ui_mgr_chk + 0x755Cu, 4u, &ctrl_chk);
        }
        if (p1_idx_valid && g_oracle_dump_frame == 0u &&
            !on_battle_loading_2d && ctrl_chk == 0u &&
            g_active_battle_streak >= 180u && (frame & 15u) == 0u) {
            uint32_t p1_force = 0xFFFFFFFFu;
            uint32_t p1_army  = 0xFFFFFFFFu;
            if (dw8_mem_scan_safe_read(unit_va + 0x44u, 4u, &p1_force) &&
                p1_force < DW8_CHEAT_MAX_FORCES &&
                dw8_mem_scan_safe_read(c8 + DW8_CHEAT_FORCE_ARRAY_OFF +
                                           p1_force * DW8_CHEAT_FORCE_STRIDE + 0x40u,
                                       4u, &p1_army) &&
                p1_army <= 3u) {
                for (uint32_t u = 0u; u < DW8_CHEAT_MAX_BATTLE_UNITS; ++u) {
                    if (u == p1_idx) continue;
                    uint32_t ava = c8 + DW8_CHEAT_UNIT_ARRAY_OFF + u * DW8_CHEAT_UNIT_STRIDE;
                    uint32_t char_id = 0xFFFFFFFFu, dead_flags = 0u;
                    if (!dw8_mem_scan_safe_read(ava + 0x30u, 4u, &char_id) ||
                        char_id > 0x487u ||
                        !dw8_mem_scan_safe_read(ava + 0x50u, 1u, &dead_flags) ||
                        (dead_flags & 0x06u) != 0u) {
                        continue;
                    }
                    uint32_t amax = 0u, acur = 0u;
                    if (!dw8_mem_scan_safe_read(ava + 0x40u, 4u, &amax) ||
                        amax < 2u || amax > 500000u ||
                        !dw8_mem_scan_safe_read(ava + 0x3Cu, 4u, &acur) ||
                        acur == 0u || acur > amax) {
                        continue;
                    }
                    uint32_t u_force = 0xFFFFFFFFu, u_army = 0xFFFFFFFFu;
                    if (!dw8_mem_scan_safe_read(ava + 0x44u, 4u, &u_force) ||
                        u_force >= DW8_CHEAT_MAX_FORCES ||
                        !dw8_mem_scan_safe_read(c8 + DW8_CHEAT_FORCE_ARRAY_OFF +
                                                    u_force * DW8_CHEAT_FORCE_STRIDE + 0x40u,
                                                4u, &u_army) ||
                        u_army != p1_army) {
                        continue;
                    }
                    if ((uint64_t)acur * 4ULL <= (uint64_t)amax * 3ULL) {
                        (void)dw8_mem_scan_safe_write(ava + 0x3Cu, 4u, amax);
                    }
                }
            }
        }
    }

    /* 2. inf_musou: keep Musou gauge == max_musou & Musou stocks == max_stocks */
    if ((g_cheat_mask & DW8_CHEAT_INF_MUSOU) && has_m) {
        uint32_t cur_m = 0u, max_m = 0u;
        if (dw8_mem_scan_safe_read(m_base + 0x2B0u, 4u, &max_m) &&
            max_m >= 1u && max_m <= 500000u &&
            dw8_mem_scan_safe_read(m_base + 0x2ACu, 4u, &cur_m)) {
            if (cur_m != max_m) {
                (void)dw8_mem_scan_safe_write(m_base + 0x2ACu, 4u, max_m);
            }
            uint32_t max_stocks = 0u, cur_stocks = 0u;
            if (dw8_mem_scan_safe_read(m_base + 0x2A9u, 1u, &max_stocks) &&
                max_stocks >= 1u && max_stocks <= 4u &&
                dw8_mem_scan_safe_read(m_base + 0x2A8u, 1u, &cur_stocks) &&
                cur_stocks != max_stocks) {
                (void)dw8_mem_scan_safe_write(m_base + 0x2A8u, 1u, max_stocks);
            }
            g_stats.last_player_musou = max_m;
            g_stats.last_player_max_musou = max_m;
            g_stats.inf_musou_clamp_ticks++;
        }
    }

    /* 3. inf_rage: keep Rage gauge == 100 */
    if ((g_cheat_mask & DW8_CHEAT_INF_RAGE) && has_m) {
        uint32_t cur_rage = 0u;
        if (dw8_mem_scan_safe_read(m_base + 0x2B4u, 4u, &cur_rage) && cur_rage <= 200u) {
            if (cur_rage != 100u) {
                (void)dw8_mem_scan_safe_write(m_base + 0x2B4u, 4u, 100u);
            }
            g_stats.last_player_rage = 100u;
            g_stats.inf_rage_clamp_ticks++;
        }
    }

    /* 4. one_hit_ko: drop active enemy units' HP (and scripted HP floor) to 1 */
    if ((g_cheat_mask & DW8_CHEAT_ONE_HIT_KO) && has_c8 && p1_idx_valid) {
        uint32_t p1_unit = c8 + DW8_CHEAT_UNIT_ARRAY_OFF + p1_idx * DW8_CHEAT_UNIT_STRIDE;
        uint32_t p1_force = 0xFFFFFFFFu;
        uint32_t p1_army  = 0xFFFFFFFFu;
        if (dw8_mem_scan_safe_read(p1_unit + 0x44u, 4u, &p1_force) &&
            p1_force < DW8_CHEAT_MAX_FORCES &&
            dw8_mem_scan_safe_read(c8 + DW8_CHEAT_FORCE_ARRAY_OFF +
                                       p1_force * DW8_CHEAT_FORCE_STRIDE + 0x40u,
                                   4u, &p1_army) &&
            p1_army <= 3u) {
            for (uint32_t u = 0u; u < DW8_CHEAT_MAX_BATTLE_UNITS; ++u) {
                if (u == p1_idx) continue;
                uint32_t uva = c8 + DW8_CHEAT_UNIT_ARRAY_OFF + u * DW8_CHEAT_UNIT_STRIDE;
                uint32_t dead_flags = 0u;
                if (!dw8_mem_scan_safe_read(uva + 0x50u, 1u, &dead_flags) ||
                    (dead_flags & 0x06u) != 0u) {
                    continue;
                }
                uint32_t max_hp = 0u, cur_hp = 0u;
                if (!dw8_mem_scan_safe_read(uva + 0x40u, 4u, &max_hp) ||
                    max_hp < 2u || max_hp > 500000u) {
                    continue;
                }
                if (!dw8_mem_scan_safe_read(uva + 0x3Cu, 4u, &cur_hp) ||
                    cur_hp <= 1u || cur_hp > max_hp) {
                    continue;
                }
                uint32_t u_force = 0xFFFFFFFFu;
                uint32_t u_army  = 0xFFFFFFFFu;
                if (!dw8_mem_scan_safe_read(uva + 0x44u, 4u, &u_force) ||
                    u_force >= DW8_CHEAT_MAX_FORCES || u_force == p1_force) {
                    continue;
                }
                if (!dw8_mem_scan_safe_read(c8 + DW8_CHEAT_FORCE_ARRAY_OFF +
                                                u_force * DW8_CHEAT_FORCE_STRIDE + 0x40u,
                                            4u, &u_army) ||
                    u_army == p1_army || u_army > 3u) {
                    continue;
                }
                uint32_t hp_floor = 0u;
                if (dw8_mem_scan_safe_read(uva + 0x24u, 4u, &hp_floor) &&
                    hp_floor > 1u && hp_floor <= max_hp) {
                    (void)dw8_mem_scan_safe_write(uva + 0x24u, 4u, 1u);
                }
                if (dw8_mem_scan_safe_write(uva + 0x3Cu, 4u, 1u)) {
                    g_stats.one_hit_ko_units_dropped++;
                }
            }
        }
    }

    /* 5. Scheduled or mask-enabled force_victory() once active 3D battle is stable */
    if (!g_stats.force_victory_triggered) {
        int should_fire = 0;
        if (g_force_victory_frame > 0u) {
            if (frame >= g_force_victory_frame && g_active_battle_streak >= 15u) {
                should_fire = 1;
            }
        } else if ((g_cheat_mask & DW8_CHEAT_FORCE_VICTORY) != 0u) {
            if (g_active_battle_streak >= 60u) {
                should_fire = 1;
            }
        }
        if (should_fire && dw8_cheat_force_victory()) {
            g_stats.force_victory_trigger_frame = frame;
            if (g_stats.victory_observed_frame == 0u) {
                g_stats.victory_observed_frame = frame;
            }
            fprintf(stderr,
                    "[test-bot] frame=%u force_victory() -> battle_result_state=2 (active_streak=%u)\n",
                    frame, g_active_battle_streak);
            if (g_proof_json_path[0]) {
                (void)dw8_cheat_write_proof_json(g_proof_json_path);
            }
        }
    }
}

void dw8_cheat_get_stats(dw8_cheat_stats_t *out_stats) {
    if (!out_stats) return;
    *out_stats = g_stats;
}

/* ============================================================================
 * 6. Live Guest Memory Unlock & Battle Telemetry Proof JSON Writer
 * ============================================================================ */

static uint32_t count_guest_u32_bitmap_bits(uint32_t base_va, uint32_t bit_count) {
    if (base_va == 0u) return 0u;
    uint32_t set_cnt = 0u;
    for (uint32_t bit = 0u; bit < bit_count; ++bit) {
        uint32_t word = 0u;
        uint32_t w_va = base_va + (bit / 32u) * 4u;
        if (dw8_mem_scan_safe_read(w_va, 4u, &word)) {
            if ((word >> (bit & 31u)) & 1u) set_cnt++;
        }
    }
    return set_cnt;
}

int dw8_cheat_write_proof_json(const char *json_path) {
    if (!json_path || !json_path[0]) return -EINVAL;

    uint32_t save_mgr = 0u, save_loaded = 0u, save_corrupt = 0u;
    if (dw8_mem_scan_safe_read(DW8_CHEAT_SAVE_MGR_PTR_VA, 4u, &save_mgr) && save_mgr != 0u) {
        (void)dw8_mem_scan_safe_read(save_mgr + 0x3Du, 1u, &save_loaded);
        (void)dw8_mem_scan_safe_read(save_mgr + 0x3Eu, 1u, &save_corrupt);
    }

    uint32_t off_tbl = 0u;
    uint32_t unlocked_officers = 0u;
    uint32_t lu_bu_27 = 0u, zuo_ci_46 = 0u, yu_jin_77 = 0u, lu_lingqi_81 = 0u;
    if (dw8_mem_scan_safe_read(DW8_CHEAT_OFFICER_TBL_PTR_VA, 4u, &off_tbl) && off_tbl != 0u) {
        for (uint32_t i = 0u; i < DW8_CHEAT_PLAYABLE_OFFICERS; ++i) {
            uint32_t f16 = 0u;
            if (dw8_mem_scan_safe_read(off_tbl + i * DW8_CHEAT_OFFICER_STRIDE + 0x54u, 2u, &f16) &&
                (f16 & 1u) != 0u) {
                unlocked_officers++;
                if (i == 27u) lu_bu_27 = 1u;
                if (i == 46u) zuo_ci_46 = 1u;
                if (i == 77u) yu_jin_77 = 1u;
                if (i == 81u) lu_lingqi_81 = 1u;
            }
        }
    }

    uint32_t prog_va = 0u;
    uint32_t stage_bits_600 = 0u;
    uint32_t story_factions_mask = 0u;
    uint8_t stage_bmap[75];
    memset(stage_bmap, 0, sizeof(stage_bmap));
    if (dw8_mem_scan_safe_read(DW8_CHEAT_PROGRESS_PTR_VA, 4u, &prog_va) && prog_va != 0u) {
        (void)dw8_mem_scan_safe_read(prog_va + 0x0F4u, 4u, &story_factions_mask);
        for (uint32_t i = 0u; i < 75u; ++i) {
            uint32_t bv = 0u;
            if (dw8_mem_scan_safe_read(prog_va + 0x5B9u + i, 1u, &bv)) {
                stage_bmap[i] = (uint8_t)(bv & 0xFFu);
                for (unsigned b = 0u; b < 8u; ++b) {
                    if ((bv >> b) & 1u) stage_bits_600++;
                }
            }
        }
    }

    uint32_t stg_tbl = 0u;
    uint32_t unlocked_stages_903 = 0u;
    uint32_t cleared_stages_903 = 0u;
    if (dw8_mem_scan_safe_read(DW8_CHEAT_STAGE_TBL_PTR_VA, 4u, &stg_tbl) && stg_tbl != 0u) {
        for (uint32_t s = 0u; s < DW8_CHEAT_TOTAL_STAGES; ++s) {
            uint32_t sva = stg_tbl + s * DW8_CHEAT_STAGE_STRIDE;
            uint32_t raw_bit16 = 0u;
            if (dw8_mem_scan_safe_read(sva + 0x02u, 2u, &raw_bit16)) {
                int16_t ubit = (int16_t)(uint16_t)raw_bit16;
                if (ubit < 0 || ubit > 599) {
                    unlocked_stages_903++;
                } else if (prog_va != 0u) {
                    /* Exact L_007F4A30 bit index inside +0x5B9 */
                    uint32_t byte_idx = (uint32_t)ubit >> 3;
                    uint32_t bit_idx  = (uint32_t)ubit & 7u;
                    if (((stage_bmap[byte_idx] >> bit_idx) & 1u) != 0u) {
                        unlocked_stages_903++;
                    }
                }
            }
            uint32_t clr0 = 0u;
            if (dw8_mem_scan_safe_read(sva + 0x18u, 1u, &clr0) && clr0 > 0u) {
                cleared_stages_903++;
            }
        }
    }

    uint32_t wpn_inv = 0u;
    uint32_t owned_wpn_slots = 0u;
    uint32_t owned_ex_categories = 0u;
    if (dw8_mem_scan_safe_read(DW8_CHEAT_WPN_INV_PTR_VA, 4u, &wpn_inv) && wpn_inv != 0u) {
        for (uint32_t w = 0u; w < DW8_CHEAT_TOTAL_WPN_SLOTS; ++w) {
            uint32_t wf = 0u;
            if (dw8_mem_scan_safe_read(wpn_inv + w * DW8_CHEAT_WPN_INV_STRIDE, 1u, &wf) &&
                (wf & 1u) != 0u) {
                owned_wpn_slots++;
            }
        }
        for (uint32_t cat = 0u; cat < DW8_CHEAT_PLAYABLE_OFFICERS; ++cat) {
            uint32_t slot = (cat < 77u) ? (cat * 3u) : (1000u + (cat - 77u) * 3u);
            uint32_t wf = 0u;
            if (dw8_mem_scan_safe_read(wpn_inv + slot * DW8_CHEAT_WPN_INV_STRIDE, 1u, &wf) &&
                (wf & 1u) != 0u) {
                owned_ex_categories++;
            }
        }
    }

    uint32_t gal_va = 0u;
    uint32_t fmv_47 = 0u, fmv_82 = 0u, bgm_110 = 0u, wpn_gal_2000 = 0u;
    if (dw8_mem_scan_safe_read(DW8_CHEAT_GALLERY_PTR_VA, 4u, &gal_va) && gal_va != 0u) {
        fmv_47       = count_guest_u32_bitmap_bits(gal_va + 0x8F0u, 47u);
        fmv_82       = count_guest_u32_bitmap_bits(gal_va + 0x8F0u, 82u);
        bgm_110      = count_guest_u32_bitmap_bits(gal_va + 0x870u, 110u);
        wpn_gal_2000 = count_guest_u32_bitmap_bits(gal_va + 0x224u, 2000u);
    }

    uint32_t dlc_count = 0u;
    int dlc_316869 = 0;
    if (dw8_steam_get_installed_dlc_count) {
        dlc_count = dw8_steam_get_installed_dlc_count();
    }
    if (dw8_steam_is_appid_installed) {
        dlc_316869 = dw8_steam_is_appid_installed(316869u);
    }

    char out[4096];
    int n = snprintf(
        out, sizeof(out),
        "{\n"
        "  \"save_state\": {\n"
        "    \"save_mgr_va\": \"0x%08X\",\n"
        "    \"save_loaded_flag\": %u,\n"
        "    \"save_corrupt_error_flag\": %u\n"
        "  },\n"
        "  \"unlocks\": {\n"
        "    \"unlocked_playable_officers_82\": %u,\n"
        "    \"lu_bu_27_unlocked\": %u,\n"
        "    \"zuo_ci_46_unlocked\": %u,\n"
        "    \"yu_jin_77_unlocked\": %u,\n"
        "    \"lu_lingqi_81_unlocked\": %u,\n"
        "    \"stage_unlock_bitmap_bits_600\": %u,\n"
        "    \"unlocked_stages_903\": %u,\n"
        "    \"cleared_stages_903\": %u,\n"
        "    \"story_factions_cleared_mask\": \"0x%04X\",\n"
        "    \"owned_ex_weapon_categories_82\": %u,\n"
        "    \"owned_weapon_inventory_slots\": %u,\n"
        "    \"weapon_gallery_bits_2000\": %u,\n"
        "    \"gallery_hd_fmvs_47\": %u,\n"
        "    \"gallery_all_movies_82\": %u,\n"
        "    \"gallery_bgm_110\": %u,\n"
        "    \"steam_installed_dlc_count\": %u,\n"
        "    \"steam_dlc_316869_installed\": %d\n"
        "  },\n"
        "  \"battle_cheats\": {\n"
        "    \"cheat_mask\": %u,\n"
        "    \"force_victory_target_frame\": %u,\n"
        "    \"ticks_total\": %u,\n"
        "    \"ticks_in_active_battle\": %u,\n"
        "    \"invincible_clamp_ticks\": %u,\n"
        "    \"inf_musou_clamp_ticks\": %u,\n"
        "    \"inf_rage_clamp_ticks\": %u,\n"
        "    \"one_hit_ko_units_dropped\": %u,\n"
        "    \"last_player_hp\": %u,\n"
        "    \"last_player_max_hp\": %u,\n"
        "    \"last_player_musou\": %u,\n"
        "    \"last_player_max_musou\": %u,\n"
        "    \"last_player_rage\": %u,\n"
        "    \"battle_state_saw_active_6\": %d,\n"
        "    \"battle_state_saw_victory_2\": %d,\n"
        "    \"force_victory_triggered\": %d,\n"
        "    \"force_victory_trigger_frame\": %u,\n"
        "    \"victory_observed_frame\": %u,\n"
        "    \"last_battle_result_state\": %u\n"
        "  }\n"
        "}\n",
        save_mgr, save_loaded, save_corrupt,
        unlocked_officers, lu_bu_27, zuo_ci_46, yu_jin_77, lu_lingqi_81,
        stage_bits_600, unlocked_stages_903, cleared_stages_903,
        story_factions_mask & 0xFFFFu,
        owned_ex_categories, owned_wpn_slots, wpn_gal_2000,
        fmv_47, fmv_82, bgm_110, dlc_count, dlc_316869,
        g_stats.cheat_mask, g_stats.force_victory_target_frame,
        g_stats.ticks_total, g_stats.ticks_in_active_battle,
        g_stats.invincible_clamp_ticks, g_stats.inf_musou_clamp_ticks,
        g_stats.inf_rage_clamp_ticks, g_stats.one_hit_ko_units_dropped,
        g_stats.last_player_hp, g_stats.last_player_max_hp,
        g_stats.last_player_musou, g_stats.last_player_max_musou,
        g_stats.last_player_rage,
        g_stats.battle_state_saw_active_6, g_stats.battle_state_saw_victory_2,
        g_stats.force_victory_triggered, g_stats.force_victory_trigger_frame,
        g_stats.victory_observed_frame, g_stats.last_battle_result_state);
    if (n < 0 || (size_t)n >= sizeof(out)) return -ENOSPC;
    return dw8_atomic_write_file(json_path, out, (size_t)n, DW8_ATOMIC_REGENERABLE_CACHE);
}

void dw8_cheat_rearm_for_next_battle(void) {
    g_active_battle_streak              = 0u;
    g_stats.battle_state_saw_active_6   = 0;
    g_stats.battle_state_saw_victory_2  = 0;
    g_stats.force_victory_triggered     = 0;
    g_stats.force_victory_trigger_frame = 0u;
    g_stats.victory_observed_frame      = 0u;
}

void dw8_cheat_shutdown(void) {
    if (!g_proof_flushed_on_shutdown && g_proof_json_path[0]) {
        g_proof_flushed_on_shutdown = 1;
        (void)dw8_cheat_write_proof_json(g_proof_json_path);
    }
}

#else
typedef int dw8_test_bot_disabled_iso_c_tu_t;
#endif /* DW8_TEST_AUTOMATION */
