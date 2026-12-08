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

static uint32_t g_steam_apps_obj       = 0;
static uint32_t g_steam_user_obj       = 0;
static uint32_t g_steam_user_stats_obj = 0;
static uint32_t g_steam_utils_obj      = 0;

/* Generic __thiscall stub for Steam C++ virtual methods (returns 0 / false safely) */
static void steam_vmethod_ret0(CPU *c) {
    DW8_RET_THISCALL(c, 0, 0);
}
static void steam_vmethod_ret1(CPU *c) {
    DW8_RET_THISCALL(c, 0, 1);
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
        dw8_shim_fn fn = steam_vmethod_ret0;
        /* ISteamApps::BIsSubscribed (0), BIsSubscribedApp (6) -> return 1 */
        if (strcmp(name, "ISteamApps") == 0 && (i == 0 || i == 6)) fn = steam_vmethod_ret1;
        /* ISteamApps::GetCurrentGameLanguage (4) -> "english" */
        if (strcmp(name, "ISteamApps") == 0 && i == 4) fn = steam_vmethod_lang;
        /* ISteamUser::BLoggedOn (1) -> return 1 */
        if (strcmp(name, "ISteamUser") == 0 && i == 1) fn = steam_vmethod_ret1;
        uint32_t th = dw8_register_com_method(name, "vmethod", fn);
        wr32(vtbl + i * 4u, th);
    }
    wr32(obj, vtbl);
    return obj;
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
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_RegisterCallback(CPU *c) {
    DW8_RET_CDECL_VOID(c);
}

static void st_SteamAPI_UnregisterCallback(CPU *c) {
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
