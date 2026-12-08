/*
 * runtime/win32/steam_api_shim.c
 *
 * Offline Steamworks stub covering all 9 steam_api.dll (__cdecl) imports.
 * Provides synthetic 32-bit C++ interface objects for ISteamApps, ISteamUser,
 * ISteamUserStats, and ISteamUtils so callers never dereference NULL.
 */
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <stdio.h>
#include <string.h>

#define DW8_STEAM_APP_ID          278080u
#define DW8_CB_USER_STATS_RECV    1101
#define DW8_CB_USER_STATS_STORED  1102
#define DW8_MAX_STEAM_CALLBACKS   32

typedef struct {
    int      used;
    uint32_t obj_va;
    int32_t  cb_id;
} steam_cb_entry_t;

static steam_cb_entry_t g_steam_cbs[DW8_MAX_STEAM_CALLBACKS];
static int g_pending_stats_recv   = 0;
static int g_pending_stats_stored = 0;

static uint32_t g_steam_apps_obj       = 0;
static uint32_t g_steam_user_obj       = 0;
static uint32_t g_steam_user_stats_obj = 0;
static uint32_t g_steam_utils_obj      = 0;

/* Generic __thiscall stubs by exact stack arg count */
static void steam_ret0_0(CPU *c) { DW8_RET_THISCALL(c, 0, 0); }
static void steam_ret0_1(CPU *c) { DW8_RET_THISCALL(c, 1, 0); }
static void steam_ret0_2(CPU *c) { DW8_RET_THISCALL(c, 2, 0); }
static void steam_ret0_3(CPU *c) { DW8_RET_THISCALL(c, 3, 0); }
static void steam_ret0_4(CPU *c) { DW8_RET_THISCALL(c, 4, 0); }
static void steam_ret1_0(CPU *c) { DW8_RET_THISCALL(c, 0, 1); }
static void steam_ret1_1(CPU *c) { DW8_RET_THISCALL(c, 1, 1); }
static void steam_vmethod_appid(CPU *c) {
    DW8_RET_THISCALL(c, 0, DW8_STEAM_APP_ID);
}
static void steam_vmethod_req_stats(CPU *c) {
    g_pending_stats_recv = 1;
    DW8_RET_THISCALL(c, 0, 1);
}
static void steam_vmethod_store_stats(CPU *c) {
    g_pending_stats_stored = 1;
    DW8_RET_THISCALL(c, 0, 1);
}
static void steam_vmethod_get_ach(CPU *c) {
    uint32_t p_ach = DW8_ARG(c, 1);
    if (p_ach) wr8(p_ach, 0u);
    DW8_RET_THISCALL(c, 2, 1);
}
static void steam_vmethod_get_stat(CPU *c) {
    uint32_t p_val = DW8_ARG(c, 1);
    if (p_val) wr32(p_val, 0u);
    DW8_RET_THISCALL(c, 2, 1);
}
static void steam_vmethod_lang(CPU *c) {
    static uint32_t s_lang_va = 0;
    if (!s_lang_va) s_lang_va = dw8_guest_strdup("english");
    DW8_RET_THISCALL(c, 0, s_lang_va);
}

static uint32_t make_steam_iface(const char *name, uint32_t slots) {
    uint32_t vtbl = dw8_com_alloc(slots * 4u);
    uint32_t obj  = dw8_com_alloc(16u);
    for (uint32_t i = 0; i < slots; ++i) {
        dw8_shim_fn fn = steam_ret0_0;
        if (strcmp(name, "ISteamApps") == 0) {
            if (i == 0) fn = steam_ret1_0;      /* BIsSubscribed() */
            else if (i == 4) fn = steam_vmethod_lang; /* GetCurrentGameLanguage() */
            else if (i == 6) fn = steam_ret1_1; /* BIsSubscribedApp(appID) */
            else if (i == 7) fn = steam_ret0_1; /* BIsDlcInstalled(appID) */
        } else if (strcmp(name, "ISteamUser") == 0) {
            if (i == 1) fn = steam_ret1_0;      /* BLoggedOn() */
        } else if (strcmp(name, "ISteamUtils") == 0) {
            if (i == 9) fn = steam_vmethod_appid; /* GetAppID() */
        } else if (strcmp(name, "ISteamUserStats") == 0) {
            switch (i) {
                case 0:  fn = steam_vmethod_req_stats;   break; /* RequestCurrentStats() */
                case 1:  fn = steam_vmethod_get_stat;    break; /* GetStat(name, float*) */
                case 2:  fn = steam_vmethod_get_stat;    break; /* GetStat(name, int*) */
                case 3:  fn = steam_ret0_2;              break; /* SetStat(name, float) */
                case 4:  fn = steam_ret0_2;              break; /* SetStat(name, int) */
                case 5:  fn = steam_ret0_4;              break; /* UpdateAvgRateStat */
                case 6:  fn = steam_vmethod_get_ach;     break; /* GetAchievement(name, bool*) */
                case 7:  fn = steam_ret1_1;              break; /* SetAchievement(name) */
                case 8:  fn = steam_ret1_1;              break; /* ClearAchievement(name) */
                case 9:  fn = steam_ret0_3;              break; /* GetAchievementAndUnlockTime */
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
    static uint32_t s_cb_buf_va = 0;
    if (!s_cb_buf_va) s_cb_buf_va = dw8_heap_alloc(256u, 1);
    if (sz > 256u) sz = 256u;
    memset(DW8_PTR(s_cb_buf_va), 0, 256u);
    memcpy(DW8_PTR(s_cb_buf_va), payload, sz);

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
        push32(c, s_cb_buf_va);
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
    for (int i = 0; i < DW8_MAX_STEAM_CALLBACKS; ++i) {
        if (!g_steam_cbs[i].used) {
            g_steam_cbs[i].used   = 1;
            g_steam_cbs[i].obj_va = cb_va;
            g_steam_cbs[i].cb_id  = cb_id;
            break;
        }
    }
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_UnregisterCallback(CPU *c) {
    uint32_t cb_va = DW8_ARG(c, 0);
    for (int i = 0; i < DW8_MAX_STEAM_CALLBACKS; ++i) {
        if (g_steam_cbs[i].used && g_steam_cbs[i].obj_va == cb_va) {
            g_steam_cbs[i].used = 0;
        }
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

void dw8_register_steam_shims(void) {
    dw8_register_import("steam_api.dll", "SteamAPI_Init",               st_SteamAPI_Init);
    dw8_register_import("steam_api.dll", "SteamAPI_Shutdown",           st_SteamAPI_Shutdown);
    dw8_register_import("steam_api.dll", "SteamAPI_RunCallbacks",       st_SteamAPI_RunCallbacks);
    dw8_register_import("steam_api.dll", "SteamAPI_RegisterCallback",   st_SteamAPI_RegisterCallback);
    dw8_register_import("steam_api.dll", "SteamAPI_UnregisterCallback", st_SteamAPI_UnregisterCallback);
    dw8_register_import("steam_api.dll", "SteamApps",                   st_SteamApps);
    dw8_register_import("steam_api.dll", "SteamUser",                   st_SteamUser);
    dw8_register_import("steam_api.dll", "SteamUserStats",              st_SteamUserStats);
    dw8_register_import("steam_api.dll", "SteamUtils",                  st_SteamUtils);
}
