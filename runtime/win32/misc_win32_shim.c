/*
 * runtime/win32/misc_win32_shim.c
 *
 * Stage-1 shims for:
 *   - ADVAPI32.dll (4 imports: in-memory registry store)
 *   - SHELL32.dll  (2 imports: save directory resolution & mkdir -p)
 *   - WINMM.dll    (5 imports: multimedia timer)
 *   - ole32.dll    (7 imports: COM init, CoTaskMem*, CoCreateInstance GUID router)
 */
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
    /* Complete 17-key default config per docs/config_registry_spec.md (0=High/On/Anisotropic, 1=Medium, 2=Low/Off) */
    reg_set_default_dword("Resolution", 3u);  /* 1280x720 (16:9) */
    reg_set_default_dword("WindowMode", 1u);  /* Windowed */
    reg_set_default_dword("Vsync",      1u);  /* 60 FPS */
    reg_set_default_dword("Filter",     1u);  /* 0=Anisotropic 16x, 1=Trilinear, 2=Bilinear, 3=Point */
    reg_set_default_dword("Setting",    1u);  /* 0=High, 1=Medium preset, 2=Low, 3=Custom */
    reg_set_default_dword("Character",  1u);  /* 0=Most(150), 1=Many(100), 2=Normal(50) */
    reg_set_default_dword("Fog",        1u);  /* 0=Farthest(1.0x), 1=Far(0.5x), 2=Normal(0.25x) */
    reg_set_default_dword("LOD",        1u);  /* 0=High, 1=Medium, 2=Low */
    reg_set_default_dword("Texture",    1u);  /* 0=High(+0 mip), 1=Medium(+1), 2=Low(+2) */
    reg_set_default_dword("Shadow",     0u);  /* 0=On, 1=Off */
    reg_set_default_dword("Shader",     1u);  /* 0=High, 1=Medium, 2=Low */
    reg_set_default_dword("PostEffect", 1u);  /* 0=High(LightShaft+DoF+Bloom), 1=Sharp Bloom(No DoF), 2=Off */
#ifdef DW8_ENABLE_FFMPEG
    reg_set_default_dword("MovieMode",  0u);  /* High quality FFmpeg cutscenes */
#else
    reg_set_default_dword("MovieMode",  2u);  /* Skip DirectShow while keeping gallery unlocked */
#endif
    reg_set_default_dword("Language",   1u);  /* Default language */
    reg_set_default_dword("BgmVolume",  15u);
    reg_set_default_dword("SeVolume",   15u);
    reg_set_default_dword("VoiceVolume",15u);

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
    char tmp_path[1088];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", ini_path);
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return;
    fprintf(fp, "[DW8]\n");
    for (int i = 0; i < DW8_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && g_reg_vals[i].type == 4u && g_reg_vals[i].size == 4u) {
            uint32_t v = 0;
            memcpy(&v, g_reg_vals[i].data, 4u);
            fprintf(fp, "%s=%u\n", g_reg_vals[i].name, v);
        }
    }
    int ok = !ferror(fp);
    if (fclose(fp) != 0) ok = 0;
    if (ok) {
        if (rename(tmp_path, ini_path) != 0) {
            remove(tmp_path);
        }
    } else {
        remove(tmp_path);
    }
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
        snprintf(save_dir, sizeof(save_dir), "%s/dw8_save", dw8_win32_get_game_dir());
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

void dw8_misc_win32_reset(void) {
    pthread_mutex_lock(&g_reg_lock);
    memset(g_reg_vals, 0, sizeof(g_reg_vals));
    g_next_hkey = 0x00400010u;
    g_reg_defaults_inited = 0;
    pthread_mutex_unlock(&g_reg_lock);
    g_next_mm_timer = 1u;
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

static void winmm_timeGetTime(CPU *c)     { DW8_RET_STDCALL(c, 0, (uint32_t)dw8_monotonic_ms()); }
static void winmm_timeBeginPeriod(CPU *c) { DW8_RET_STDCALL(c, 1, 0u); } /* TIMERR_NOERROR */
static void winmm_timeEndPeriod(CPU *c)   { DW8_RET_STDCALL(c, 1, 0u); }
static void winmm_timeSetEvent(CPU *c)    { DW8_RET_STDCALL(c, 5, g_next_mm_timer++); }
static void winmm_timeKillEvent(CPU *c)   { DW8_RET_STDCALL(c, 1, 0u); }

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

static void ole_CoInitialize(CPU *c)          { DW8_RET_STDCALL(c, 1, DW8_S_OK); }
static void ole_CoInitializeEx(CPU *c)        { DW8_RET_STDCALL(c, 2, DW8_S_OK); }
static void ole_CoUninitialize(CPU *c)        { DW8_RET_STDCALL_VOID(c, 0); }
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
