/*
 * runtime/win32/steam_api_shim.c
 *
 * Offline Steamworks stub covering all 9 steam_api.dll (__cdecl) imports.
 * Provides synthetic 32-bit C++ interface objects for ISteamApps, ISteamUser,
 * ISteamUserStats, and ISteamUtils so callers never dereference NULL.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "atomic_file.h"
#include "save_backup.h"
#include "steam_dlc_table.h"
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

__attribute__((weak)) extern uint32_t dw8_misc_get_language_id(void);

#define DW8_STEAM_APP_ID          DW8_STEAM_BASE_APP_ID
#define DW8_STEAM_DLC_TABLE_VA    0x00A03A40u
#define DW8_STEAM_DLC_COUNT       12u
#define DW8_STEAM_ALL_DLC_COUNT   DW8_STEAM_DLC_ROW_COUNT
#define DW8_CB_USER_STATS_RECV    1101
#define DW8_CB_USER_STATS_STORED  1102
#define DW8_MAX_STEAM_CALLBACKS   32
#define DW8_MAX_ACHIEVEMENTS      128
#define DW8_MAX_STATS             64

typedef struct {
    int      used;
    uint32_t obj_va;
    int32_t  cb_id;
} steam_cb_entry_t;

typedef struct {
    char     name[64];
    uint8_t  achieved;
    uint32_t unlock_time;
} dw8_ach_entry_t;

typedef struct {
    char     name[64];
    uint32_t raw_bits;
} dw8_stat_entry_t;

static steam_cb_entry_t g_steam_cbs[DW8_MAX_STEAM_CALLBACKS];
static int g_pending_stats_recv   = 0;
static int g_pending_stats_stored = 0;

static uint32_t g_steam_apps_obj       = 0;
static uint32_t g_steam_user_obj       = 0;
static uint32_t g_steam_user_stats_obj = 0;
static uint32_t g_steam_utils_obj      = 0;
static uint32_t g_steam_lang_tc_va     = 0;
static uint32_t g_steam_lang_sc_va     = 0;
static uint32_t g_steam_cb_buf_va      = 0;
static uint64_t g_dlc_logged_mask      = 0u;

static pthread_mutex_t g_dlc_mtx       = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_dyn_dlc_indices[DW8_STEAM_DLC_ROW_COUNT];
static uint32_t g_dyn_dlc_count        = 0;
static int      g_dyn_dlc_scanned      = 0;

static pthread_mutex_t  g_steam_stats_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_ach_entry_t  g_achs[DW8_MAX_ACHIEVEMENTS];
static int              g_ach_count = 0;
static dw8_stat_entry_t g_stats[DW8_MAX_STATS];
static int              g_stat_count = 0;
static int              g_stats_loaded = 0;
static int              g_stats_dirty  = 0;

static void steam_mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void steam_get_ach_ini_path(char *out, size_t cap) {
    const char *docs = getenv("DW8_DOCS_DIR");
    if (docs && docs[0]) {
        steam_mkdir_p(docs);
        snprintf(out, cap, "%s/dw8_achievements.ini", docs);
    } else {
        char save_dir[1024];
        snprintf(save_dir, sizeof(save_dir), "%s/dw8_save", dw8_win32_get_writable_base_dir());
        steam_mkdir_p(save_dir);
        snprintf(out, cap, "%s/dw8_achievements.ini", save_dir);
    }
}

static void steam_stats_load_locked(void) {
    if (g_stats_loaded) return;
    g_stats_loaded = 1;
    g_ach_count = 0;
    g_stat_count = 0;
    g_stats_dirty = 0;

    char path[1088];
    steam_get_ach_ini_path(path, sizeof(path));
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    int sec = 0; /* 1=Achievements, 2=Stats */
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                           line[len - 1] == ' ' || line[len - 1] == '\t')) {
            line[--len] = '\0';
        }
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#' || *p == ';') continue;
        if (*p == '[') {
            if (strncasecmp(p, "[Achievements]", 14) == 0) sec = 1;
            else if (strncasecmp(p, "[Stats]", 7) == 0) sec = 2;
            else sec = 0;
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *v = eq + 1;
        size_t klen = strlen(k);
        while (klen > 0 && (k[klen - 1] == ' ' || k[klen - 1] == '\t')) k[--klen] = '\0';
        while (*v == ' ' || *v == '\t') v++;
        if (!k[0]) continue;

        if (sec == 1 && g_ach_count < DW8_MAX_ACHIEVEMENTS) {
            unsigned int ach = 0;
            unsigned long ts = 0;
            if (sscanf(v, "%u,%lu", &ach, &ts) >= 1) {
                dw8_ach_entry_t *e = &g_achs[g_ach_count++];
                snprintf(e->name, sizeof(e->name), "%s", k);
                e->achieved = (ach != 0u) ? 1u : 0u;
                e->unlock_time = (uint32_t)ts;
            }
        } else if (sec == 2 && g_stat_count < DW8_MAX_STATS) {
            unsigned long bits = strtoul(v, NULL, 0);
            dw8_stat_entry_t *e = &g_stats[g_stat_count++];
            snprintf(e->name, sizeof(e->name), "%s", k);
            e->raw_bits = (uint32_t)bits;
        }
    }
    fclose(fp);
}

static void steam_stats_save_locked(void) {
    char path[1088];
    steam_get_ach_ini_path(path, sizeof(path));

    char buf[16384];
    size_t off = 0u;
    int n = snprintf(buf + off, sizeof(buf) - off, "[Achievements]\n");
    if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
    off += (size_t)n;
    for (int i = 0; i < g_ach_count; ++i) {
        n = snprintf(buf + off, sizeof(buf) - off, "%s=%u,%u\n",
                     g_achs[i].name, (unsigned)g_achs[i].achieved, g_achs[i].unlock_time);
        if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
        off += (size_t)n;
    }
    n = snprintf(buf + off, sizeof(buf) - off, "\n[Stats]\n");
    if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
    off += (size_t)n;
    for (int i = 0; i < g_stat_count; ++i) {
        n = snprintf(buf + off, sizeof(buf) - off, "%s=0x%08X\n",
                     g_stats[i].name, g_stats[i].raw_bits);
        if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
        off += (size_t)n;
    }
    if (!dw8_validate_ini(buf, off, NULL)) return;
    if (dw8_atomic_write_file(path, buf, off, DW8_ATOMIC_CRITICAL_DATA) == 0) {
        g_stats_dirty = 0;
        char parent_dir[1088];
        snprintf(parent_dir, sizeof(parent_dir), "%s", path);
        char *slash = strrchr(parent_dir, '/');
        if (slash && slash != parent_dir) {
            *slash = '\0';
        } else if (slash == parent_dir) {
            parent_dir[1] = '\0';
        } else {
            snprintf(parent_dir, sizeof(parent_dir), ".");
        }
        (void)dw8_save_backup_trigger(parent_dir, 0, "achievements_flush");
    }
}

/* Generic __thiscall stubs by exact stack arg count */
static void steam_ret0_0(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET0, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 0, 0); }
static void steam_ret0_1(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET0, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 1, 0); }
static void steam_ret0_2(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET0, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 2, 0); }
static void steam_ret0_3(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET0, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 3, 0); }
static void steam_ret0_4(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET0, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 4, 0); }
static void steam_ret1_0(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET1, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 0, 1); }
static void steam_ret1_1(CPU *c) { dw8_stub_hit(DW8_STUB_STEAM_API_RET1, DW8_STUB_CALLER_EIP(c)); DW8_RET_THISCALL(c, 1, 1); }
static void steam_vmethod_appid(CPU *c) {
    DW8_RET_THISCALL(c, 0, DW8_STEAM_APP_ID);
}
static void steam_vmethod_req_stats(CPU *c) {
    pthread_mutex_lock(&g_steam_stats_mtx);
    steam_stats_load_locked();
    pthread_mutex_unlock(&g_steam_stats_mtx);
    g_pending_stats_recv = 1;
    DW8_RET_THISCALL(c, 0, 1);
}
static void steam_vmethod_store_stats(CPU *c) {
    pthread_mutex_lock(&g_steam_stats_mtx);
    steam_stats_load_locked();
    steam_stats_save_locked();
    pthread_mutex_unlock(&g_steam_stats_mtx);
    g_pending_stats_stored = 1;
    DW8_RET_THISCALL(c, 0, 1);
}
static void steam_vmethod_get_ach(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    uint32_t p_ach   = DW8_ARG(c, 1);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));

    uint8_t val = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) {
                val = g_achs[i].achieved ? 1u : 0u;
                break;
            }
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    if (p_ach) wr8(p_ach, val);
    DW8_RET_THISCALL(c, 2, 1);
}
static void steam_vmethod_set_ach(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        int found = -1;
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) { found = i; break; }
        }
        if (found < 0 && g_ach_count < DW8_MAX_ACHIEVEMENTS) {
            found = g_ach_count++;
            memset(&g_achs[found], 0, sizeof(g_achs[found]));
            snprintf(g_achs[found].name, sizeof(g_achs[found].name), "%s", name);
        }
        if (found >= 0 && !g_achs[found].achieved) {
            g_achs[found].achieved = 1u;
            g_achs[found].unlock_time = (uint32_t)time(NULL);
            g_stats_dirty = 1;
            steam_stats_save_locked();
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    DW8_RET_THISCALL(c, 1, 1);
}
static void steam_vmethod_clear_ach(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) {
                g_achs[i].achieved = 0u;
                g_achs[i].unlock_time = 0u;
                g_stats_dirty = 1;
                steam_stats_save_locked();
                break;
            }
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    DW8_RET_THISCALL(c, 1, 1);
}
static void steam_vmethod_get_ach_time(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    uint32_t p_ach   = DW8_ARG(c, 1);
    uint32_t p_time  = DW8_ARG(c, 2);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));
    uint8_t ach = 0u;
    uint32_t ts = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) {
                ach = g_achs[i].achieved ? 1u : 0u;
                ts  = g_achs[i].unlock_time;
                break;
            }
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    if (p_ach) wr8(p_ach, ach);
    if (p_time) wr32(p_time, ts);
    DW8_RET_THISCALL(c, 3, 1);
}
static void steam_vmethod_get_stat(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    uint32_t p_val   = DW8_ARG(c, 1);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));
    uint32_t val = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        for (int i = 0; i < g_stat_count; ++i) {
            if (strcmp(g_stats[i].name, name) == 0) {
                val = g_stats[i].raw_bits;
                break;
            }
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    if (p_val) wr32(p_val, val);
    DW8_RET_THISCALL(c, 2, 1);
}
static void steam_vmethod_set_stat(CPU *c) {
    uint32_t name_va  = DW8_ARG(c, 0);
    uint32_t raw_bits = DW8_ARG(c, 1);
    char name[64] = "";
    if (name_va) dw8_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_steam_stats_mtx);
        steam_stats_load_locked();
        int found = -1;
        for (int i = 0; i < g_stat_count; ++i) {
            if (strcmp(g_stats[i].name, name) == 0) { found = i; break; }
        }
        if (found < 0 && g_stat_count < DW8_MAX_STATS) {
            found = g_stat_count++;
            memset(&g_stats[found], 0, sizeof(g_stats[found]));
            snprintf(g_stats[found].name, sizeof(g_stats[found].name), "%s", name);
        }
        if (found >= 0) {
            g_stats[found].raw_bits = raw_bits;
            g_stats_dirty = 1;
        }
        pthread_mutex_unlock(&g_steam_stats_mtx);
    }
    DW8_RET_THISCALL(c, 2, 1);
}
static void steam_vmethod_lang(CPU *c) {
    uint32_t lang = dw8_misc_get_language_id ? dw8_misc_get_language_id() : 1u;
    if (lang == 0u) {
        if (!g_steam_lang_tc_va) g_steam_lang_tc_va = dw8_guest_strdup("tchinese");
        DW8_RET_THISCALL(c, 0, g_steam_lang_tc_va);
    } else {
        if (!g_steam_lang_sc_va) g_steam_lang_sc_va = dw8_guest_strdup("schinese");
        DW8_RET_THISCALL(c, 0, g_steam_lang_sc_va);
    }
}

static int steam_rel_file_exists(const char *rel_path) {
    const char *gdir = dw8_win32_get_game_dir();
    if (!gdir || !gdir[0] || !rel_path || !rel_path[0]) return 0;

    char direct[1024];
    snprintf(direct, sizeof(direct), "%s/%s", gdir, rel_path);
    struct stat st;
    if (stat(direct, &st) == 0 && S_ISREG(st.st_mode)) {
        return 1;
    }

    char resolved[1024];
    if (dw8_win32_resolve_path(rel_path, resolved, sizeof(resolved), 0) == 0) {
        if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
            return 1;
        }
    }
    if (dw8_vfs_file_exists(rel_path)) {
        return 1;
    }
    return 0;
}

static int steam_has_dlc_payload(void) {
    return steam_rel_file_exists("RES/D00000E.bin") ||
           steam_rel_file_exists("RES/D00000T.bin") ||
           steam_rel_file_exists("RES/D00000S.bin") ||
           steam_rel_file_exists("RES/D00000J.bin") ||
           steam_rel_file_exists("RES_EMP/D14690T.bin") ||
           steam_rel_file_exists("RES_EMP/D14690E.bin") ||
           steam_rel_file_exists("RES_EMP/D14690S.bin") ||
           steam_rel_file_exists("RES_EMP/D14690J.bin") ||
           steam_rel_file_exists("res/d00000e.bin") ||
           steam_rel_file_exists("res/d00000t.bin") ||
           steam_rel_file_exists("res/d00000s.bin") ||
           steam_rel_file_exists("res/d00000j.bin") ||
           steam_rel_file_exists("res_emp/d14690t.bin") ||
           steam_rel_file_exists("res_emp/d14690e.bin") ||
           steam_rel_file_exists("res_emp/d14690s.bin") ||
           steam_rel_file_exists("res_emp/d14690j.bin");
}

static int steam_has_dlc_manifest(uint32_t res_id) {
    static const char kRegions[4] = { 'E', 'T', 'S', 'J' };
    static const char kRegionsLower[4] = { 'e', 't', 's', 'j' };
    if (res_id == 0u) return 0;
    char rel[128];
    for (int r = 0; r < 4; ++r) {
        snprintf(rel, sizeof(rel), "RES/%u%c.bin", res_id, kRegions[r]);
        if (steam_rel_file_exists(rel)) return 1;
        snprintf(rel, sizeof(rel), "RES_EMP/%u%c.bin", res_id, kRegions[r]);
        if (steam_rel_file_exists(rel)) return 1;
        snprintf(rel, sizeof(rel), "res/%u%c.bin", res_id, kRegionsLower[r]);
        if (steam_rel_file_exists(rel)) return 1;
        snprintf(rel, sizeof(rel), "res_emp/%u%c.bin", res_id, kRegionsLower[r]);
        if (steam_rel_file_exists(rel)) return 1;
    }
    return 0;
}

static int steam_entry_has_dlc_manifest(const dw8_steam_dlc_entry_t *e) {
    if (!e) return 0;
    if (e->res_id != 0u && steam_has_dlc_manifest(e->res_id)) return 1;
    if (e->appid != 0u && e->appid != e->res_id && steam_has_dlc_manifest(e->appid)) return 1;
    return 0;
}

static int steam_guest_readable(uint32_t va, size_t len) {
    if (g_dw8_mem_base == NULL || len == 0u || len > (size_t)UINT32_MAX) return 0;
    return dw8_mem_is_committed(va, (uint32_t)len);
}

static uint32_t steam_resolve_res_id(uint32_t app_id, int *out_row_idx) {
    uint32_t res_id = 0u;
    int row_idx = -1;
    if (steam_guest_readable(DW8_STEAM_DLC_TABLE_VA, (size_t)DW8_STEAM_DLC_COUNT * 8u)) {
        for (uint32_t i = 0; i < DW8_STEAM_DLC_COUNT; ++i) {
            uint32_t sid = rd32(DW8_STEAM_DLC_TABLE_VA + i * 8u);
            uint32_t rid = rd32(DW8_STEAM_DLC_TABLE_VA + i * 8u + 4u);
            if (sid >= 300000u && rid >= 300000u && sid == app_id) {
                res_id = rid;
                const dw8_steam_dlc_entry_t *by_res = dw8_steam_dlc_find_by_res_id(rid);
                row_idx = dw8_steam_dlc_index_of(by_res);
                break;
            }
        }
    }
    if (res_id == 0u) {
        const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_find_by_appid(app_id);
        if (e) {
            res_id = (e->res_id != 0u) ? e->res_id : e->appid;
            row_idx = dw8_steam_dlc_index_of(e);
        }
    }
    if (out_row_idx) *out_row_idx = row_idx;
    return res_id;
}

static void steam_ensure_dyn_dlc_list(void) {
    pthread_mutex_lock(&g_dlc_mtx);
    if (g_dyn_dlc_scanned) {
        pthread_mutex_unlock(&g_dlc_mtx);
        return;
    }
    g_dyn_dlc_count = 0u;
    const char *disable = getenv("DW8_DISABLE_DLC");
    if (!disable || strcmp(disable, "1") != 0) {
        if (steam_has_dlc_payload()) {
            const uint32_t total = dw8_steam_dlc_count();
            for (uint32_t i = 0u; i < total; ++i) {
                const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
                if (e && steam_entry_has_dlc_manifest(e)) {
                    g_dyn_dlc_indices[g_dyn_dlc_count++] = i;
                }
            }
        }
    }
    __atomic_store_n(&g_dyn_dlc_scanned, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_dlc_mtx);
}

uint32_t dw8_steam_get_installed_dlc_count(void) {
    steam_ensure_dyn_dlc_list();
    pthread_mutex_lock(&g_dlc_mtx);
    uint32_t count = g_dyn_dlc_count;
    pthread_mutex_unlock(&g_dlc_mtx);
    return count;
}

static void steam_vmethod_get_dlc_count(CPU *c) {
    DW8_RET_THISCALL(c, 0, dw8_steam_get_installed_dlc_count());
}

static void steam_vmethod_get_dlc_data_by_index(CPU *c) {
    int32_t  i_dlc       = (int32_t)DW8_ARG(c, 0);
    uint32_t p_appid     = DW8_ARG(c, 1);
    uint32_t p_available = DW8_ARG(c, 2);
    uint32_t p_name      = DW8_ARG(c, 3);
    int32_t  cch_name    = (int32_t)DW8_ARG(c, 4);

    steam_ensure_dyn_dlc_list();
    pthread_mutex_lock(&g_dlc_mtx);
    if (i_dlc < 0 || (uint32_t)i_dlc >= g_dyn_dlc_count) {
        pthread_mutex_unlock(&g_dlc_mtx);
        DW8_RET_THISCALL(c, 5, 0u);
        return;
    }
    uint32_t row_idx = g_dyn_dlc_indices[(uint32_t)i_dlc];
    pthread_mutex_unlock(&g_dlc_mtx);

    const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(row_idx);
    if (!e) {
        DW8_RET_THISCALL(c, 5, 0u);
        return;
    }
    if (p_appid)     wr32(p_appid, e->appid);
    if (p_available) wr8(p_available, 1u);
    if (p_name && cch_name > 0) {
        char label[128];
        int n = (e->name && e->name[0])
                    ? snprintf(label, sizeof(label), "%s", e->name)
                    : snprintf(label, sizeof(label), "DW8 DLC %u", e->appid);
        size_t copy_len = (n > 0) ? (size_t)n : 0u;
        if (copy_len >= sizeof(label)) copy_len = sizeof(label) - 1u;
        if (copy_len >= (size_t)cch_name) copy_len = (size_t)cch_name - 1u;
        memcpy(DW8_PTR(p_name), label, copy_len);
        wr8(p_name + (uint32_t)copy_len, 0u);
    }
    DW8_RET_THISCALL(c, 5, 1u);
}

int dw8_steam_is_appid_installed(uint32_t app_id) {
    const char *disable = getenv("DW8_DISABLE_DLC");
    if (disable && strcmp(disable, "1") == 0) {
        return 0;
    }

    int row_idx = -1;
    uint32_t res_id = steam_resolve_res_id(app_id, &row_idx);
    const dw8_steam_dlc_entry_t *e = (row_idx >= 0)
                                         ? dw8_steam_dlc_get((uint32_t)row_idx)
                                         : dw8_steam_dlc_find_by_appid(app_id);
    if (!e && res_id != 0u) {
        e = dw8_steam_dlc_find_by_res_id(res_id);
    }
    if (row_idx < 0 && e) {
        row_idx = dw8_steam_dlc_index_of(e);
    }
    if (res_id == 0u && e) {
        res_id = (e->res_id != 0u) ? e->res_id : e->appid;
    }
    if (res_id == 0u) {
        return 0;
    }

    int has_payload  = steam_has_dlc_payload();
    int has_manifest = has_payload
                           ? (steam_has_dlc_manifest(res_id) || steam_entry_has_dlc_manifest(e))
                           : 0;
    int installed = (has_payload && has_manifest) ? 1 : 0;
    if (row_idx >= 0 && (uint32_t)row_idx < DW8_STEAM_DLC_ROW_COUNT) {
        uint64_t mask_snap = __atomic_load_n(&g_dlc_logged_mask, __ATOMIC_ACQUIRE);
        if (!dw8_steam_dlc_mask_test(mask_snap, (uint32_t)row_idx)) {
            dw8_steam_dlc_mask_set(&g_dlc_logged_mask, (uint32_t)row_idx);
            fprintf(stderr, "[steam_api] BIsDlcInstalled(%u -> %u) -> %d (payload=%d, manifest=%d)\n",
                    app_id, res_id, installed, has_payload, has_manifest);
        }
    }
    return installed;
}

static void steam_vmethod_is_dlc_installed(CPU *c) {
    uint32_t app_id = DW8_ARG(c, 0);
    DW8_RET_THISCALL(c, 1, dw8_steam_is_appid_installed(app_id) ? 1u : 0u);
}

static uint32_t make_steam_iface(const char *name, uint32_t slots) {
    uint32_t vtbl = dw8_com_alloc(slots * 4u);
    uint32_t obj  = dw8_com_alloc(16u);
    for (uint32_t i = 0; i < slots; ++i) {
        dw8_shim_fn fn = steam_ret0_0;
        if (strcmp(name, "ISteamApps") == 0) {
            if (i == 0) fn = steam_ret1_0;                       /* BIsSubscribed() */
            else if (i == 4) fn = steam_vmethod_lang;            /* GetCurrentGameLanguage() */
            else if (i == 6) fn = steam_ret1_1;                  /* BIsSubscribedApp(appID) */
            else if (i == 7) fn = steam_vmethod_is_dlc_installed;/* BIsDlcInstalled(appID) */
            else if (i == 10) fn = steam_vmethod_get_dlc_count;  /* GetDLCCount() */
            else if (i == 11) fn = steam_vmethod_get_dlc_data_by_index; /* BGetDLCDataByIndex(...) */
        } else if (strcmp(name, "ISteamUser") == 0) {
            if (i == 1) fn = steam_ret1_0;      /* BLoggedOn() */
        } else if (strcmp(name, "ISteamUtils") == 0) {
            if (i == 9) fn = steam_vmethod_appid; /* GetAppID() */
        } else if (strcmp(name, "ISteamUserStats") == 0) {
            switch (i) {
                case 0:  fn = steam_vmethod_req_stats;   break; /* RequestCurrentStats() */
                case 1:  fn = steam_vmethod_get_stat;    break; /* GetStat(name, float*) */
                case 2:  fn = steam_vmethod_get_stat;    break; /* GetStat(name, int*) */
                case 3:  fn = steam_vmethod_set_stat;    break; /* SetStat(name, float) */
                case 4:  fn = steam_vmethod_set_stat;    break; /* SetStat(name, int) */
                case 5:  fn = steam_ret0_4;              break; /* UpdateAvgRateStat */
                case 6:  fn = steam_vmethod_get_ach;     break; /* GetAchievement(name, bool*) */
                case 7:  fn = steam_vmethod_set_ach;     break; /* SetAchievement(name) */
                case 8:  fn = steam_vmethod_clear_ach;   break; /* ClearAchievement(name) */
                case 9:  fn = steam_vmethod_get_ach_time;break; /* GetAchievementAndUnlockTime */
                case 10: fn = steam_vmethod_store_stats; break; /* StoreStats() */
                case 11: fn = steam_ret0_1;              break; /* GetAchievementIcon */
                case 12: fn = steam_ret0_2;              break; /* GetAchievementDisplayAttribute */
                case 13: fn = steam_ret0_3;              break; /* IndicateAchievementProgress */
                default: fn = steam_ret0_0;              break;
            }
        }
        uint32_t th = dw8_register_com_method(name, "vmethod", fn);
        wr32(vtbl + i * 4u, th);
    }
    wr32(obj, vtbl);
    return obj;
}

static void dispatch_steam_callback(CPU *c, int32_t cb_id, const void *payload, uint32_t sz) {
    if (!g_steam_cb_buf_va) g_steam_cb_buf_va = dw8_heap_alloc(256u, 1);
    if (sz > 256u) sz = 256u;
    memset(DW8_PTR(g_steam_cb_buf_va), 0, 256u);
    memcpy(DW8_PTR(g_steam_cb_buf_va), payload, sz);

    uint32_t saved_ebx = c->ebx;
    uint32_t saved_esi = c->esi;
    uint32_t saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp;
    uint32_t saved_ecx = c->ecx;
    uint32_t saved_esp = c->esp;
    for (int i = 0; i < DW8_MAX_STEAM_CALLBACKS; ++i) {
        if (!g_steam_cbs[i].used || g_steam_cbs[i].cb_id != cb_id) continue;
        uint32_t cb_obj = g_steam_cbs[i].obj_va;
        uint32_t vtbl = rd32(cb_obj);
        /* MSVC reverses overloaded Run(): vtbl[1] is virtual void Run(void *pvParam) */
        uint32_t run_fn = rd32(vtbl + 4u);
        if (!run_fn) continue;
        c->ecx = cb_obj;
        push32(c, g_steam_cb_buf_va);
        push32(c, 0x0EFFFFFAu);
        dispatch(c, run_fn);
        c->esp = saved_esp;
    }
    c->ebx = saved_ebx;
    c->esi = saved_esi;
    c->edi = saved_edi;
    c->ebp = saved_ebp;
    c->ecx = saved_ecx;
}

static void ensure_steam_objects(void) {
    if (!g_steam_apps_obj)       g_steam_apps_obj       = make_steam_iface("ISteamApps", 24);
    if (!g_steam_user_obj)       g_steam_user_obj       = make_steam_iface("ISteamUser", 24);
    if (!g_steam_user_stats_obj) g_steam_user_stats_obj = make_steam_iface("ISteamUserStats", 40);
    if (!g_steam_utils_obj)      g_steam_utils_obj      = make_steam_iface("ISteamUtils", 32);
}

/* All 9 steam_api.dll functions are __cdecl */
static void st_SteamAPI_Init(CPU *c) {
    ensure_steam_objects();
    fprintf(stderr, "[steam_api] SteamAPI_Init() -> 1 (offline stub)\n");
    DW8_RET_CDECL(c, 1);
}

static void st_SteamAPI_Shutdown(CPU *c) {
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_RunCallbacks(CPU *c) {
    if (g_pending_stats_recv) {
        g_pending_stats_recv = 0;
        /* UserStatsReceived_t: uint64 m_nGameID, int32 m_eResult(1=OK), uint64 m_steamIDUser */
        struct {
            uint64_t game_id;
            int32_t  result;
            uint64_t steam_id;
        } __attribute__((packed)) ev = { (uint64_t)DW8_STEAM_APP_ID, 1, 0x0110000100000001ull };
        fprintf(stderr, "[steam_api] Dispatching UserStatsReceived_t (AppID=%u, OK)\n", DW8_STEAM_APP_ID);
        dispatch_steam_callback(c, DW8_CB_USER_STATS_RECV, &ev, (uint32_t)sizeof(ev));
    }
    if (g_pending_stats_stored) {
        g_pending_stats_stored = 0;
        struct {
            uint64_t game_id;
            int32_t  result;
        } __attribute__((packed)) ev = { (uint64_t)DW8_STEAM_APP_ID, 1 };
        dispatch_steam_callback(c, DW8_CB_USER_STATS_STORED, &ev, (uint32_t)sizeof(ev));
    }
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_RegisterCallback(CPU *c) {
    uint32_t cb_va = DW8_ARG(c, 0);
    int32_t  cb_id = (int32_t)DW8_ARG(c, 1);
    if (cb_va) {
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) | 0x01u)); /* k_ECallbackFlagsRegistered */
        wr32(cb_va + 8u, (uint32_t)cb_id);
        int free_slot = -1;
        int updated = 0;
        for (int i = 0; i < DW8_MAX_STEAM_CALLBACKS; ++i) {
            if (g_steam_cbs[i].used && g_steam_cbs[i].obj_va == cb_va) {
                g_steam_cbs[i].cb_id = cb_id;
                updated = 1;
                break;
            }
            if (free_slot < 0 && !g_steam_cbs[i].used) {
                free_slot = i;
            }
        }
        if (!updated && free_slot >= 0) {
            g_steam_cbs[free_slot].used   = 1;
            g_steam_cbs[free_slot].obj_va = cb_va;
            g_steam_cbs[free_slot].cb_id  = cb_id;
        }
    }
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_UnregisterCallback(CPU *c) {
    uint32_t cb_va = DW8_ARG(c, 0);
    if (cb_va) {
        int32_t stored_id = (int32_t)rd32(cb_va + 8u);
        for (int i = 0; i < DW8_MAX_STEAM_CALLBACKS; ++i) {
            if (g_steam_cbs[i].used && g_steam_cbs[i].obj_va == cb_va &&
                (g_steam_cbs[i].cb_id == stored_id || stored_id == 0)) {
                g_steam_cbs[i].used = 0;
            }
        }
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) & ~0x01u));
    }
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamApps(CPU *c) {
    ensure_steam_objects();
    DW8_RET_CDECL(c, g_steam_apps_obj);
}

static void st_SteamUser(CPU *c) {
    ensure_steam_objects();
    DW8_RET_CDECL(c, g_steam_user_obj);
}

static void st_SteamUserStats(CPU *c) {
    ensure_steam_objects();
    DW8_RET_CDECL(c, g_steam_user_stats_obj);
}

static void st_SteamUtils(CPU *c) {
    ensure_steam_objects();
    DW8_RET_CDECL(c, g_steam_utils_obj);
}

static void st_SteamAPI_IsSteamRunning(CPU *c) {
    DW8_RET_CDECL(c, 1u);
}

static void st_SteamAPI_RestartAppIfNecessary(CPU *c) {
    DW8_RET_CDECL(c, 0u);
}

/* ============================================================================
 * Offline DNS / Winsock2 / WinHTTP / WinINet Instant-Reject Shims
 * Guarantees zero blocking DNS lookups or network stalls on Y700.
 * ============================================================================ */
static _Thread_local uint32_t g_tls_wsa_last_error = DW8_WSAHOST_NOT_FOUND;

static void wsa_WSAStartup(CPU *c) {
    uint32_t data_va = DW8_ARG(c, 1);
    if (data_va >= 0x10000u) {
        memset(DW8_PTR(data_va), 0, 400u);
        wr16(data_va + 0u, 0x0202u);
        wr16(data_va + 2u, 0x0202u);
    }
    g_tls_wsa_last_error = 0u;
    DW8_RET_STDCALL(c, 2, 0u);
}

static void wsa_WSACleanup(CPU *c) {
    DW8_RET_STDCALL(c, 0, 0u);
}

static void wsa_WSAGetLastError(CPU *c) {
    DW8_RET_STDCALL(c, 0, g_tls_wsa_last_error);
}

static void wsa_WSASetLastError(CPU *c) {
    g_tls_wsa_last_error = DW8_ARG(c, 0);
    DW8_RET_STDCALL_VOID(c, 1);
}

static void wsa_getaddrinfo(CPU *c) {
    uint32_t res_va = DW8_ARG(c, 3);
    if (res_va >= 0x10000u) wr32(res_va, 0u);
    g_tls_wsa_last_error = DW8_WSAHOST_NOT_FOUND;
    dw8_set_last_error(c, DW8_WSAHOST_NOT_FOUND);
    DW8_RET_STDCALL(c, 4, DW8_WSAHOST_NOT_FOUND);
}

static void wsa_freeaddrinfo(CPU *c) {
    DW8_RET_STDCALL_VOID(c, 1);
}

static void wsa_gethostbyname(CPU *c) {
    g_tls_wsa_last_error = DW8_WSAHOST_NOT_FOUND;
    dw8_set_last_error(c, DW8_WSAHOST_NOT_FOUND);
    DW8_RET_STDCALL(c, 1, 0u);
}

static void wsa_socket(CPU *c) {
    g_tls_wsa_last_error = DW8_WSAENETUNREACH;
    dw8_set_last_error(c, DW8_WSAENETUNREACH);
    DW8_RET_STDCALL(c, 3, 0xFFFFFFFFu); /* INVALID_SOCKET */
}

static void wsa_connect(CPU *c) {
    g_tls_wsa_last_error = DW8_WSAENETUNREACH;
    dw8_set_last_error(c, DW8_WSAENETUNREACH);
    DW8_RET_STDCALL(c, 3, 0xFFFFFFFFu); /* SOCKET_ERROR */
}

static void wsa_send_recv(CPU *c) {
    g_tls_wsa_last_error = DW8_WSAENETUNREACH;
    DW8_RET_STDCALL(c, 4, 0xFFFFFFFFu);
}

static void wsa_closesocket(CPU *c) {
    DW8_RET_STDCALL(c, 1, 0u);
}

static void wsa_select(CPU *c) {
    g_tls_wsa_last_error = DW8_WSAENETUNREACH;
    DW8_RET_STDCALL(c, 5, 0u);
}

static void net_winhttp_fail_5(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    dw8_set_last_error(c, 12007u); /* ERROR_WINHTTP_NAME_NOT_RESOLVED */
    DW8_RET_STDCALL(c, 5, 0u);
}

static void net_winhttp_fail_4(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    dw8_set_last_error(c, 12007u);
    DW8_RET_STDCALL(c, 4, 0u);
}

static void net_winhttp_fail_7(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    dw8_set_last_error(c, 12007u);
    DW8_RET_STDCALL(c, 7, 0u);
}

static void net_wininet_fail_5(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    dw8_set_last_error(c, 12007u); /* ERROR_INTERNET_NAME_NOT_RESOLVED */
    DW8_RET_STDCALL(c, 5, 0u);
}

static void net_wininet_fail_6(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    dw8_set_last_error(c, 12007u);
    DW8_RET_STDCALL(c, 6, 0u);
}

static void net_close_handle(CPU *c) {
    dw8_stub_hit(DW8_STUB_OFFLINE_NET_REJECT, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 1, 1u);
}

void dw8_register_network_offline_shims(void) {
    dw8_register_import("ws2_32.dll",  "WSAStartup",       wsa_WSAStartup);
    dw8_register_import("ws2_32.dll",  "WSACleanup",       wsa_WSACleanup);
    dw8_register_import("ws2_32.dll",  "WSAGetLastError",  wsa_WSAGetLastError);
    dw8_register_import("ws2_32.dll",  "WSASetLastError",  wsa_WSASetLastError);
    dw8_register_import("ws2_32.dll",  "getaddrinfo",      wsa_getaddrinfo);
    dw8_register_import("ws2_32.dll",  "GetAddrInfoW",     wsa_getaddrinfo);
    dw8_register_import("ws2_32.dll",  "freeaddrinfo",     wsa_freeaddrinfo);
    dw8_register_import("ws2_32.dll",  "FreeAddrInfoW",    wsa_freeaddrinfo);
    dw8_register_import("ws2_32.dll",  "gethostbyname",    wsa_gethostbyname);
    dw8_register_import("ws2_32.dll",  "socket",           wsa_socket);
    dw8_register_import("ws2_32.dll",  "connect",          wsa_connect);
    dw8_register_import("ws2_32.dll",  "send",             wsa_send_recv);
    dw8_register_import("ws2_32.dll",  "recv",             wsa_send_recv);
    dw8_register_import("ws2_32.dll",  "closesocket",      wsa_closesocket);
    dw8_register_import("ws2_32.dll",  "select",           wsa_select);

    dw8_register_import("winhttp.dll", "WinHttpOpen",        net_winhttp_fail_5);
    dw8_register_import("winhttp.dll", "WinHttpConnect",     net_winhttp_fail_4);
    dw8_register_import("winhttp.dll", "WinHttpOpenRequest", net_winhttp_fail_7);
    dw8_register_import("winhttp.dll", "WinHttpCloseHandle", net_close_handle);

    dw8_register_import("wininet.dll", "InternetOpenA",       net_wininet_fail_5);
    dw8_register_import("wininet.dll", "InternetOpenW",       net_wininet_fail_5);
    dw8_register_import("wininet.dll", "InternetOpenUrlA",    net_wininet_fail_6);
    dw8_register_import("wininet.dll", "InternetOpenUrlW",    net_wininet_fail_6);
    dw8_register_import("wininet.dll", "InternetCloseHandle", net_close_handle);
}

void dw8_steam_reset(void) {
    memset(g_steam_cbs, 0, sizeof(g_steam_cbs));
    g_pending_stats_recv   = 0;
    g_pending_stats_stored = 0;
    g_steam_apps_obj       = 0;
    g_steam_user_obj       = 0;
    g_steam_user_stats_obj = 0;
    g_steam_utils_obj      = 0;
    g_steam_lang_tc_va     = 0;
    g_steam_lang_sc_va     = 0;
    g_steam_cb_buf_va      = 0;
    pthread_mutex_lock(&g_dlc_mtx);
    __atomic_store_n(&g_dlc_logged_mask, 0u, __ATOMIC_RELEASE);
    g_dyn_dlc_count        = 0u;
    __atomic_store_n(&g_dyn_dlc_scanned, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_dlc_mtx);
    pthread_mutex_lock(&g_steam_stats_mtx);
    g_stats_loaded         = 0;
    g_stats_dirty          = 0;
    g_ach_count            = 0;
    g_stat_count           = 0;
    pthread_mutex_unlock(&g_steam_stats_mtx);
}

void dw8_register_steam_shims(void) {
    dw8_register_import("steam_api.dll", "SteamAPI_Init",                  st_SteamAPI_Init);
    dw8_register_import("steam_api.dll", "SteamAPI_Shutdown",              st_SteamAPI_Shutdown);
    dw8_register_import("steam_api.dll", "SteamAPI_RunCallbacks",          st_SteamAPI_RunCallbacks);
    dw8_register_import("steam_api.dll", "SteamAPI_RegisterCallback",      st_SteamAPI_RegisterCallback);
    dw8_register_import("steam_api.dll", "SteamAPI_UnregisterCallback",    st_SteamAPI_UnregisterCallback);
    dw8_register_import("steam_api.dll", "SteamAPI_IsSteamRunning",        st_SteamAPI_IsSteamRunning);
    dw8_register_import("steam_api.dll", "SteamAPI_RestartAppIfNecessary", st_SteamAPI_RestartAppIfNecessary);
    dw8_register_import("steam_api.dll", "SteamApps",                      st_SteamApps);
    dw8_register_import("steam_api.dll", "SteamUser",                      st_SteamUser);
    dw8_register_import("steam_api.dll", "SteamUserStats",                 st_SteamUserStats);
    dw8_register_import("steam_api.dll", "SteamUtils",                     st_SteamUtils);
    dw8_register_network_offline_shims();
}
