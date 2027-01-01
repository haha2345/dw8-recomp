/*
 * runtime/win32/misc_win32_shim.c
 *
 * Stage-1 shims for:
 *   - ADVAPI32.dll (4 imports: in-memory registry store)
 *   - SHELL32.dll  (2 imports: save directory resolution & mkdir -p)
 *   - WINMM.dll    (5 imports: multimedia timer)
 *   - ole32.dll    (7 imports: COM init, CoTaskMem*, CoCreateInstance GUID router)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "win32_common.h"
#include "atomic_file.h"
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>

/* ============================================================================
 * ADVAPI32.dll (4 imports) - simple in-memory registry key/value store
 * ============================================================================ */
#define DW8_MAX_REG_VALS 128

typedef struct {
    int      used;
    char     name[128];
    uint32_t type;
    uint8_t  data[256];
    uint32_t size;
} reg_val_t;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static reg_val_t       g_reg_vals[DW8_MAX_REG_VALS];
static uint32_t        g_next_hkey = 0x00400010u;
static int             g_reg_defaults_inited = 0;

static void reg_upsert_dword(const char *name, uint32_t val, int overwrite) {
    int free_slot = -1;
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, name) == 0) {
            if (!overwrite) return;
            g_reg_vals[i].type = 4u; /* REG_DWORD */
            g_reg_vals[i].size = 4u;
            memcpy(g_reg_vals[i].data, &val, 4u);
            return;
        }
        if (free_slot < 0 && !g_reg_vals[i].used) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        g_reg_vals[free_slot].used = 1;
        snprintf(g_reg_vals[free_slot].name, sizeof(g_reg_vals[free_slot].name), "%s", name);
        g_reg_vals[free_slot].type = 4u; /* REG_DWORD */
        g_reg_vals[free_slot].size = 4u;
        memcpy(g_reg_vals[free_slot].data, &val, 4u);
    }
}

static void reg_set_default_dword(const char *name, uint32_t val) {
    reg_upsert_dword(name, val, 0);
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static void reg_load_config_ini(const char *ini_path) {
    if (!ini_path || !ini_path[0]) return;
    FILE *fp = fopen(ini_path, "r");
    if (!fp) {
        fprintf(stderr, "[advapi32] DW8_CONFIG_INI not readable: \"%s\"\n", ini_path);
        return;
    }

    char line[512];
    int applied = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = trim_ws(line);
        if (!p[0] || p[0] == '#' || p[0] == ';' || p[0] == '[') {
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_ws(p);
        char *val_str = trim_ws(eq + 1);
        if (!key[0] || !val_str[0]) continue;

        char *endptr = NULL;
        unsigned long parsed = strtoul(val_str, &endptr, 0);
        if (endptr == val_str) continue;

        reg_upsert_dword(key, (uint32_t)parsed, 1);
        applied++;
    }
    fclose(fp);
    fprintf(stderr, "[advapi32] Loaded %d registry overrides from DW8_CONFIG_INI=\"%s\"\n",
            applied, ini_path);
}

static void reg_ensure_defaults(void) {
    if (g_reg_defaults_inited) return;
    g_reg_defaults_inited = 1;
    /* Y700 Gen 5 (TB323FU) native 3040x1904 (16:10 @120Hz 2:1 -> 60 FPS) defaults */
    reg_set_default_dword("Resolution",      10u);   /* 1920x1200 (16:10 Hor+ logical; Y700 native 3040x1904) */
    reg_set_default_dword("NativeWidth",     3040u); /* Y700 native width */
    reg_set_default_dword("NativeHeight",    1904u); /* Y700 native height */
    reg_set_default_dword("TargetRefreshHz", 120u);
    reg_set_default_dword("TargetFps",       60u);
    reg_set_default_dword("DtNormalize",     1u);
    reg_set_default_dword("WindowMode",      0u);    /* Borderless / Fullscreen native */
    reg_set_default_dword("Vsync",           1u);    /* 60 FPS (120 Hz 2:1 pacing) */
    reg_set_default_dword("Filter",          0u);    /* 0=Anisotropic 16x */
    reg_set_default_dword("Setting",         0u);    /* 0=High */
    reg_set_default_dword("Character",       0u);    /* 0=Most(150) */
    reg_set_default_dword("Fog",             0u);    /* 0=Farthest(1.0x) */
    reg_set_default_dword("LOD",             0u);    /* 0=High */
    reg_set_default_dword("Texture",         0u);    /* 0=High(+0 mip) */
    reg_set_default_dword("Shadow",          0u);    /* 0=On */
    reg_set_default_dword("Shader",          0u);    /* 0=High */
    reg_set_default_dword("PostEffect",      0u);    /* 0=On (High preset in Launch.exe) */
#ifdef DW8_ENABLE_FFMPEG
    reg_set_default_dword("MovieMode",       0u);    /* High quality FFmpeg cutscenes */
#else
    reg_set_default_dword("MovieMode",       2u);    /* Skip DirectShow while keeping gallery unlocked */
#endif
    reg_set_default_dword("Language",        1u);    /* Default language */
    reg_set_default_dword("BgmVolume",       15u);
    reg_set_default_dword("SeVolume",        15u);
    reg_set_default_dword("VoiceVolume",     15u);

    /* Apply Android/launcher INI overrides when DW8_CONFIG_INI is configured */
    reg_load_config_ini(getenv("DW8_CONFIG_INI"));
}

void dw8_reg_reload_config_ini(void) {
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    reg_load_config_ini(getenv("DW8_CONFIG_INI"));
    pthread_mutex_unlock(&g_reg_lock);
}

static void adv_RegOpenKeyExA(CPU *c) {
    char subkey[256];
    dw8_read_cstr(DW8_ARG(c, 1), subkey, sizeof(subkey));
    uint32_t phk = DW8_ARG(c, 4);
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    uint32_t hk = g_next_hkey++;
    pthread_mutex_unlock(&g_reg_lock);
    if (phk) wr32(phk, hk);
    fprintf(stderr, "[advapi32] RegOpenKeyExA(\"%s\") -> 0x%X\n", subkey, hk);
    DW8_RET_STDCALL(c, 5, DW8_ERROR_SUCCESS);
}

static void adv_RegCreateKeyExA(CPU *c) {
    char subkey[256];
    dw8_read_cstr(DW8_ARG(c, 1), subkey, sizeof(subkey));
    uint32_t phk  = DW8_ARG(c, 7);
    uint32_t disp = DW8_ARG(c, 8);
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    uint32_t hk = g_next_hkey++;
    pthread_mutex_unlock(&g_reg_lock);
    if (phk) wr32(phk, hk);
    if (disp) wr32(disp, 1u); /* REG_CREATED_NEW_KEY */
    fprintf(stderr, "[advapi32] RegCreateKeyExA(\"%s\") -> 0x%X\n", subkey, hk);
    DW8_RET_STDCALL(c, 9, DW8_ERROR_SUCCESS);
}

static void adv_RegQueryValueExA(CPU *c) {
    char vname[128];
    dw8_read_cstr(DW8_ARG(c, 1), vname, sizeof(vname));
    uint32_t type_va = DW8_ARG(c, 3);
    uint32_t data_va = DW8_ARG(c, 4);
    uint32_t len_va  = DW8_ARG(c, 5);

    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, vname) == 0) {
            if (type_va) wr32(type_va, g_reg_vals[i].type);
            uint32_t cap = len_va ? rd32(len_va) : 0;
            if (len_va) wr32(len_va, g_reg_vals[i].size);
            if (data_va != 0u && cap < g_reg_vals[i].size) {
                pthread_mutex_unlock(&g_reg_lock);
                DW8_RET_STDCALL(c, 6, DW8_ERROR_MORE_DATA);
                return;
            }
            if (data_va != 0u && g_reg_vals[i].size > 0u) {
                memcpy(DW8_PTR(data_va), g_reg_vals[i].data, g_reg_vals[i].size);
            }
            pthread_mutex_unlock(&g_reg_lock);
            DW8_RET_STDCALL(c, 6, DW8_ERROR_SUCCESS);
            return;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    /* Return ERROR_FILE_NOT_FOUND so DW8 uses its clean built-in defaults */
    DW8_RET_STDCALL(c, 6, DW8_ERROR_FILE_NOT_FOUND);
}

static void reg_save_config_ini(const char *ini_path) {
    if (!ini_path || !ini_path[0]) return;
    char buf[8192];
    size_t off = 0u;
    int n = snprintf(buf + off, sizeof(buf) - off, "[DW8]\n");
    if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
    off += (size_t)n;
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && g_reg_vals[i].type == 4u && g_reg_vals[i].size == 4u) {
            uint32_t v = 0;
            memcpy(&v, g_reg_vals[i].data, 4u);
            n = snprintf(buf + off, sizeof(buf) - off, "%s=%u\n", g_reg_vals[i].name, v);
            if (n < 0 || (size_t)n >= sizeof(buf) - off) return;
            off += (size_t)n;
        }
    }
    if (!dw8_validate_ini(buf, off, NULL)) return;
    (void)dw8_config_ini_write_atomic(ini_path, buf, off, 0);
}

static void adv_RegSetValueExA(CPU *c) {
    char vname[128];
    dw8_read_cstr(DW8_ARG(c, 1), vname, sizeof(vname));
    uint32_t type    = DW8_ARG(c, 3);
    uint32_t data_va = DW8_ARG(c, 4);
    uint32_t cb      = DW8_ARG(c, 5);
    if (cb > sizeof(g_reg_vals[0].data)) cb = sizeof(g_reg_vals[0].data);

    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    int slot = -1;
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, vname) == 0) {
            slot = i; break;
        }
        if (slot < 0 && !g_reg_vals[i].used) slot = i;
    }
    if (slot >= 0) {
        g_reg_vals[slot].used = 1;
        snprintf(g_reg_vals[slot].name, sizeof(g_reg_vals[slot].name), "%s", vname);
        g_reg_vals[slot].type = type;
        g_reg_vals[slot].size = cb;
        if (data_va && cb > 0) memcpy(g_reg_vals[slot].data, DW8_PTR(data_va), cb);
        if (type == 4u && cb == 4u) {
            reg_save_config_ini(getenv("DW8_CONFIG_INI"));
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    DW8_RET_STDCALL(c, 6, DW8_ERROR_SUCCESS);
}

/* ============================================================================
 * SHELL32.dll (2 imports)
 * ============================================================================ */
static void mkdir_p(const char *path) {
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

static void sh32_SHGetSpecialFolderPathA(CPU *c) {
    uint32_t path_va = DW8_ARG(c, 1);
    char save_dir[1024];
    const char *docs_env = getenv("DW8_DOCS_DIR");
    if (docs_env && docs_env[0]) {
        snprintf(save_dir, sizeof(save_dir), "%s", docs_env);
    } else {
        snprintf(save_dir, sizeof(save_dir), "%s/dw8_save", dw8_win32_get_writable_base_dir());
    }
    mkdir_p(save_dir);
    if (path_va) {
        snprintf((char *)DW8_PTR(path_va), 260, "%s", save_dir);
    }
    DW8_RET_STDCALL(c, 4, 1);
}

static void sh32_SHCreateDirectoryExA(CPU *c) {
    char wp[1024], hp[1024];
    dw8_read_cstr(DW8_ARG(c, 1), wp, sizeof(wp));
    dw8_win32_resolve_path(wp, hp, sizeof(hp), 1);
    mkdir_p(hp);
    DW8_RET_STDCALL(c, 3, DW8_ERROR_SUCCESS);
}

/* ============================================================================
 * WINMM.dll (5 imports)
 * ============================================================================ */
static uint32_t g_next_mm_timer = 1u;
static float    g_dt_target_fps = 60.0f;

void dw8_misc_get_y700_native_res(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = 3040u;
    if (out_h) *out_h = 1904u;
}

void dw8_dt_set_target_fps(float target_fps) {
    if (target_fps >= 20.0f && target_fps <= 240.0f) {
        __atomic_store(&g_dt_target_fps, &target_fps, __ATOMIC_RELEASE);
    }
}

float dw8_dt_normalize_sec(float raw_dt_sec) {
    if (!(raw_dt_sec > 0.0f)) return 1.0f / 60.0f;
    if (raw_dt_sec < (1.0f / 240.0f)) return 1.0f / 240.0f;
    if (raw_dt_sec > 0.05f) return 0.05f; /* prevent physics/QTE step explosion on pause/hitch */
    return raw_dt_sec;
}

float dw8_dt_get_scale(uint64_t frame_delta_ns) {
    float raw_sec = (float)frame_delta_ns / 1000000000.0f;
    float norm_sec = dw8_dt_normalize_sec(raw_sec);
    float target_fps = 60.0f;
    __atomic_load(&g_dt_target_fps, &target_fps, __ATOMIC_ACQUIRE);
    if (target_fps < 20.0f) target_fps = 60.0f;
    return norm_sec * target_fps;
}

static pthread_mutex_t g_dt_lock = PTHREAD_MUTEX_INITIALIZER;
static int      g_dt_norm_inited = 0;
static int      g_dt_norm_enabled = 1;
static uint32_t g_dt_reset_gen = 1u;
static _Thread_local uint32_t g_dt_tls_gen = 0u;
static _Thread_local uint64_t g_dt_prev_raw_ns = 0ull;
static _Thread_local uint64_t g_dt_prev_virt_ns = 0ull;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
static int                    g_dt_fl_inited = 0;
static int                    g_dt_fl_enabled = 0;
static pthread_t              g_dt_main_tid;
static int                    g_dt_has_main_tid = 0;
#endif

static int reg_get_dt_normalize(void) {
    uint32_t dt_norm = 1u;
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, "DtNormalize") == 0 &&
            g_reg_vals[i].size >= 4u) {
            memcpy(&dt_norm, g_reg_vals[i].data, 4u);
            break;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    return (dt_norm != 0u) ? 1 : 0;
}

uint64_t dw8_dt_advance_monotonic_ns(uint64_t raw_ns) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled()) {
        return raw_ns;
    }
    if (__atomic_load_n(&g_dt_fl_inited, __ATOMIC_ACQUIRE) == 0) {
        const char *fl_env = getenv("DW8_BOT_FRAME_LOCKED_QPC");
        int fl_en = (fl_env && fl_env[0] == '1' && fl_env[1] == '\0') ? 1 : 0;
        pthread_mutex_lock(&g_dt_lock);
        if (!g_dt_fl_inited) {
            g_dt_fl_enabled = fl_en;
            __atomic_store_n(&g_dt_fl_inited, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_dt_lock);
    }
#endif
    int init_enabled = 1;
    if (__atomic_load_n(&g_dt_norm_inited, __ATOMIC_ACQUIRE) == 0) {
        const char *force_orig = getenv("DW8_FORCE_ORIG");
        const char *env = getenv("DW8_DT_NORMALIZE");
        if (force_orig && force_orig[0] == '1' && force_orig[1] == '\0') {
            init_enabled = 0;
        } else if (env && env[0] == '0' && env[1] == '\0') {
            init_enabled = 0;
        } else if (env && env[0] == '1' && env[1] == '\0') {
            init_enabled = 1;
        } else {
            init_enabled = reg_get_dt_normalize();
        }
    }
    pthread_mutex_lock(&g_dt_lock);
    if (!g_dt_norm_inited) {
        g_dt_norm_enabled = init_enabled;
        __atomic_store_n(&g_dt_norm_inited, 1, __ATOMIC_RELEASE);
    }
    int enabled = g_dt_norm_enabled;
    uint32_t cur_gen = __atomic_load_n(&g_dt_reset_gen, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_dt_lock);
    if (!enabled) {
        return raw_ns;
    }
    /* Per-thread TLS state prevents audio/background threads from clobbering main-thread hitch clamping (NEW-B10). */
    if (g_dt_tls_gen != cur_gen) {
        g_dt_tls_gen = cur_gen;
        g_dt_prev_raw_ns = 0ull;
        g_dt_prev_virt_ns = 0ull;
    }
    if (g_dt_prev_raw_ns == 0ull) {
        g_dt_prev_raw_ns = raw_ns;
        g_dt_prev_virt_ns = raw_ns;
        return raw_ns;
    }
    uint64_t delta_ns = (raw_ns > g_dt_prev_raw_ns) ? (raw_ns - g_dt_prev_raw_ns) : 0ull;
    if (delta_ns > 50000000ULL) {
        /* Clamp frame hitches > 50 ms smoothly to 33.3 ms so cloth/cape/ragdoll physics & QTE timers stay stable */
        delta_ns = 33333333ULL;
    }
    g_dt_prev_raw_ns = raw_ns;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    /* Under multi-worker bot simulation, clamp in-battle main-thread frame hitches > 16.67 ms to
     * 16.67 ms (1/60s) instead of 33.3 ms (2/60s) so 4-6 concurrent GPU workers never advance stage
     * timers at 2x speed, while never returning 0 on sub-frame spin-wait polls. */
    if (g_dt_fl_enabled && delta_ns > 16666667ULL &&
        __atomic_load_n(&g_dt_has_main_tid, __ATOMIC_ACQUIRE) != 0 &&
        pthread_equal(pthread_self(), g_dt_main_tid) &&
        dw8_mem_check_guest_range(0x00ABB7B0ULL, 4u) == 0 && rd32(0x00ABB7B0u) == 6u &&
        dw8_mem_check_guest_range(0x00AAEDC8ULL, 4u) == 0 && rd32(0x00AAEDC8u) >= 0x10000u &&
        dw8_mem_check_guest_range(0x00AAEEF4ULL, 4u) == 0 && rd32(0x00AAEEF4u) >= 0x10000u &&
        (dw8_mem_check_guest_range(0x00AC20BCULL, 4u) != 0 || rd32(0x00AC20BCu) < 0x10000u ||
         dw8_mem_check_guest_range((uint64_t)rd32(0x00AC20BCu) + 0x755CULL, 4u) != 0 ||
         rd32(rd32(0x00AC20BCu) + 0x755Cu) == 0u)) {
        delta_ns = 16666667ULL;
    }
#endif
    g_dt_prev_virt_ns += delta_ns;
    return g_dt_prev_virt_ns;
}

void dw8_misc_win32_reset(void) {
    pthread_mutex_lock(&g_reg_lock);
    memset(g_reg_vals, 0, sizeof(g_reg_vals));
    g_next_hkey = 0x00400010u;
    g_reg_defaults_inited = 0;
    pthread_mutex_unlock(&g_reg_lock);
    g_next_mm_timer = 1u;
    float fps = 60.0f;
    __atomic_store(&g_dt_target_fps, &fps, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_dt_lock);
    __atomic_store_n(&g_dt_norm_inited, 0, __ATOMIC_RELEASE);
    g_dt_norm_enabled = 1;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    __atomic_store_n(&g_dt_fl_inited, 0, __ATOMIC_RELEASE);
    g_dt_fl_enabled = 0;
#endif
    __atomic_add_fetch(&g_dt_reset_gen, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_dt_lock);
    g_dt_tls_gen = 0u;
    g_dt_prev_raw_ns = 0ull;
    g_dt_prev_virt_ns = 0ull;
}

uint32_t dw8_misc_get_language_id(void) {
    uint32_t lang = 1u;
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, "Language") == 0 &&
            g_reg_vals[i].size >= 4u) {
            memcpy(&lang, g_reg_vals[i].data, 4u);
            break;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    return (lang == 0u) ? 0u : 1u;
}

static void winmm_timeGetTime(CPU *c) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_time_get_time_ms) {
        if (dw8_det_k32_poll_tick) dw8_det_k32_poll_tick();
        DW8_RET_STDCALL(c, 0, dw8_det_time_get_time_ms());
        return;
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t raw_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint32_t ms = (uint32_t)(dw8_dt_advance_monotonic_ns(raw_ns) / 1000000ull);
    DW8_RET_STDCALL(c, 0, ms);
}
static void winmm_timeBeginPeriod(CPU *c) { dw8_stub_hit(DW8_STUB_WINMM_TIME_BEGIN_PERIOD, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 0u); } /* TIMERR_NOERROR */
static void winmm_timeEndPeriod(CPU *c)   { dw8_stub_hit(DW8_STUB_WINMM_TIME_END_PERIOD, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 0u); }
static void winmm_timeSetEvent(CPU *c)    { dw8_stub_hit(DW8_STUB_WINMM_TIME_SET_EVENT, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 5, g_next_mm_timer++); }
static void winmm_timeKillEvent(CPU *c)   { dw8_stub_hit(DW8_STUB_WINMM_TIME_KILL_EVENT, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 0u); }

/* ============================================================================
 * ole32.dll (7 imports) + CoCreateInstance GUID dispatcher
 * ============================================================================ */
/* CLSID_XAudio2:              5a508685-a254-4fba-9b82-9a24b00306af */
static const dw8_guid_t kCLSID_XAudio2 = {
    0x5a508685u, 0xa254u, 0x4fbau, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}
};
/* CLSID_XAudio2Debug:         db05ea35-0329-4d4b-a53a-6dead03d3852 */
static const dw8_guid_t kCLSID_XAudio2Debug = {
    0xdb05ea35u, 0x0329u, 0x4d4bu, {0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52}
};
/* CLSID_AudioVolumeMeter (XAudio2 2.7): cac1105f-619b-4d04-831a-44e1cbf12d57 */
static const dw8_guid_t kCLSID_AudioVolumeMeter27 = {
    0xcac1105fu, 0x619bu, 0x4d04u, {0x83, 0x1a, 0x44, 0xe1, 0xcb, 0xf1, 0x2d, 0x57}
};
/* CLSID_AudioVolumeMeter (legacy 2.4-2.6): 6a93130e-1d53-41d1-a9cf-e758800bb179 */
static const dw8_guid_t kCLSID_AudioVolumeMeter = {
    0x6a93130eu, 0x1d53u, 0x41d1u, {0xa9, 0xcf, 0xe7, 0x58, 0x80, 0x0b, 0xb1, 0x79}
};
/* CLSID_AudioVolumeMeterDbg:  2139e6da-c341-4774-9ac3-b4e026347f64 */
static const dw8_guid_t kCLSID_AudioVolumeMeterDebug = {
    0x2139e6dau, 0xc341u, 0x4774u, {0x9a, 0xc3, 0xb4, 0xe0, 0x26, 0x34, 0x7f, 0x64}
};
/* CLSID_AudioReverb (XAudio2 2.7): 6a93130e-cb4e-4ce1-a9cf-e758800bb179 */
static const dw8_guid_t kCLSID_AudioReverb27 = {
    0x6a93130eu, 0xcb4eu, 0x4ce1u, {0xa9, 0xcf, 0xe7, 0x58, 0x80, 0x0b, 0xb1, 0x79}
};
/* CLSID_AudioReverb (legacy): f4769300-b949-4df9-b333-00d33932e9a6 */
static const dw8_guid_t kCLSID_AudioReverb = {
    0xf4769300u, 0xb949u, 0x4df9u, {0xb3, 0x33, 0x00, 0xd3, 0x39, 0x32, 0xe9, 0xa6}
};
/* CLSID_AudioReverbDebug:     c2633b16-471b-4498-b8c5-4f0959e2ec09 */
static const dw8_guid_t kCLSID_AudioReverbDebug = {
    0xc2633b16u, 0x471bu, 0x4498u, {0xb8, 0xc5, 0x4f, 0x09, 0x59, 0xe2, 0xec, 0x09}
};
/* CLSID_FilterGraph:          e436ebb3-524f-11ce-9f53-0020af0ba770 */
static const dw8_guid_t kCLSID_FilterGraph = {
    0xe436ebb3u, 0x524fu, 0x11ceu, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
/* CLSID_WMAsfReader:          187463a0-5bb7-11d3-acbe-0080c75e246e */
static const dw8_guid_t kCLSID_WMAsfReader = {
    0x187463a0u, 0x5bb7u, 0x11d3u, {0xac, 0xbe, 0x00, 0x80, 0xc7, 0x5e, 0x24, 0x6e}
};

static void ole_CoInitialize(CPU *c)          { dw8_stub_hit(DW8_STUB_OLE32_COINIT_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, DW8_S_OK); }
static void ole_CoInitializeEx(CPU *c)        { dw8_stub_hit(DW8_STUB_OLE32_COINIT_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 2, DW8_S_OK); }
static void ole_CoUninitialize(CPU *c)        { dw8_stub_hit(DW8_STUB_OLE32_COINIT_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL_VOID(c, 0); }
static void ole_CoFreeUnusedLibraries(CPU *c) { DW8_RET_STDCALL_VOID(c, 0); }
static void ole_CoTaskMemAlloc(CPU *c)        { DW8_RET_STDCALL(c, 1, dw8_heap_alloc(DW8_ARG(c, 0), 1)); }
static void ole_CoTaskMemFree(CPU *c)         { dw8_heap_free(DW8_ARG(c, 0)); DW8_RET_STDCALL_VOID(c, 1); }

static void ole_CoCreateInstance(CPU *c) {
    uint32_t clsid_va = DW8_ARG(c, 0);
    uint32_t riid_va  = DW8_ARG(c, 3);
    uint32_t ppv_va   = DW8_ARG(c, 4);

    if (!clsid_va || !riid_va || !ppv_va) {
        DW8_RET_STDCALL(c, 5, DW8_E_POINTER);
        return;
    }

    dw8_guid_t clsid, riid;
    dw8_read_guid(clsid_va, &clsid);
    dw8_read_guid(riid_va, &riid);

    char clsid_s[64], riid_s[64];
    dw8_guid_format(&clsid, clsid_s, sizeof(clsid_s));
    dw8_guid_format(&riid, riid_s, sizeof(riid_s));

    uint32_t obj = 0;
    if (dw8_guid_eq(&clsid, &kCLSID_XAudio2) || dw8_guid_eq(&clsid, &kCLSID_XAudio2Debug)) {
        obj = dw8_xaudio2_create_instance(&riid);
    } else if (dw8_guid_eq(&clsid, &kCLSID_AudioVolumeMeter27) ||
               dw8_guid_eq(&clsid, &kCLSID_AudioVolumeMeter) ||
               dw8_guid_eq(&clsid, &kCLSID_AudioVolumeMeterDebug)) {
        obj = dw8_xaudio2_create_xapo("AudioVolumeMeter", &riid);
    } else if (dw8_guid_eq(&clsid, &kCLSID_AudioReverb27) ||
               dw8_guid_eq(&clsid, &kCLSID_AudioReverb) ||
               dw8_guid_eq(&clsid, &kCLSID_AudioReverbDebug)) {
        obj = dw8_xaudio2_create_xapo("AudioReverb", &riid);
    } else if (dw8_guid_eq(&clsid, &kCLSID_FilterGraph)) {
        obj = dw8_dshow_create_filter_graph(&riid);
    } else if (dw8_guid_eq(&clsid, &kCLSID_WMAsfReader)) {
        obj = dw8_dshow_create_wmasf_reader(&riid);
    }

    if (obj) {
        wr32(ppv_va, obj);
        fprintf(stderr, "[ole32] CoCreateInstance(clsid=%s, iid=%s) -> 0x%08X\n",
                clsid_s, riid_s, obj);
        DW8_RET_STDCALL(c, 5, DW8_S_OK);
        return;
    }

    wr32(ppv_va, 0);
    fprintf(stderr, "[ole32] CoCreateInstance(UNKNOWN clsid=%s, iid=%s) -> CLASS_E_CLASSNOTAVAILABLE\n",
            clsid_s, riid_s);
    DW8_RET_STDCALL(c, 5, DW8_CLASS_E_CLASSNOTAVAILABLE);
}

void dw8_register_advapi32_shell32_winmm_ole32_shims(void) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    g_dt_main_tid = pthread_self();
    __atomic_store_n(&g_dt_has_main_tid, 1, __ATOMIC_RELEASE);
#endif
    /* ADVAPI32.dll (4) */
    dw8_register_import("ADVAPI32.dll", "RegOpenKeyExA",    adv_RegOpenKeyExA);
    dw8_register_import("ADVAPI32.dll", "RegCreateKeyExA",  adv_RegCreateKeyExA);
    dw8_register_import("ADVAPI32.dll", "RegQueryValueExA", adv_RegQueryValueExA);
    dw8_register_import("ADVAPI32.dll", "RegSetValueExA",   adv_RegSetValueExA);

    /* SHELL32.dll (2) */
    dw8_register_import("SHELL32.dll", "SHGetSpecialFolderPathA", sh32_SHGetSpecialFolderPathA);
    dw8_register_import("SHELL32.dll", "SHCreateDirectoryExA",    sh32_SHCreateDirectoryExA);

    /* WINMM.dll (5) */
    dw8_register_import("WINMM.dll", "timeGetTime",     winmm_timeGetTime);
    dw8_register_import("WINMM.dll", "timeBeginPeriod", winmm_timeBeginPeriod);
    dw8_register_import("WINMM.dll", "timeEndPeriod",   winmm_timeEndPeriod);
    dw8_register_import("WINMM.dll", "timeSetEvent",    winmm_timeSetEvent);
    dw8_register_import("WINMM.dll", "timeKillEvent",   winmm_timeKillEvent);

    /* ole32.dll (7) */
    dw8_register_import("ole32.dll", "CoInitialize",          ole_CoInitialize);
    dw8_register_import("ole32.dll", "CoInitializeEx",        ole_CoInitializeEx);
    dw8_register_import("ole32.dll", "CoUninitialize",        ole_CoUninitialize);
    dw8_register_import("ole32.dll", "CoFreeUnusedLibraries", ole_CoFreeUnusedLibraries);
    dw8_register_import("ole32.dll", "CoTaskMemAlloc",        ole_CoTaskMemAlloc);
    dw8_register_import("ole32.dll", "CoTaskMemFree",         ole_CoTaskMemFree);
    dw8_register_import("ole32.dll", "CoCreateInstance",      ole_CoCreateInstance);
}
