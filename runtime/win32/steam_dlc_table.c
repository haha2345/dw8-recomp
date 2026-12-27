/*
 * runtime/win32/steam_dlc_table.c
 *
 * SteamDB-verified 21-row DLC table for DW8XLCE (AppID 278080).
 * Thread-safe by immutability; bitmask setter uses atomic OR when supported.
 */
#include "steam_dlc_table.h"

#include <stddef.h>

static const dw8_steam_dlc_entry_t k_steam_dlc_rows[DW8_STEAM_DLC_ROW_COUNT] = {
    { 316440u, 316440u, 349930u, "DW8XLCE - SPECIAL COSTUME PACK 1 & SPECIAL WEAPON" },
    { 316441u, 316441u, 349931u, "DW8XLCE - SPECIAL COSTUME PACK 2" },
    { 316442u, 316442u, 349932u, "DW8XLCE - OLD COSTUME PACK 1" },
    { 316443u, 316443u, 349933u, "DW8XLCE - OLD COSTUME PACK 2" },
    { 316444u, 316444u, 349934u, "DW8XLCE - OLD COSTUME PACK 3" },
    { 316445u, 316445u, 349935u, "DW8XLCE - OLD COSTUME PACK 4" },
    { 316446u, 316446u,      0u, "DW8XLCE - POWERFUL WEAPON PACK" },
    { 316447u, 316447u,      0u, "DW8XLCE - UNIQUE WEAPON PACK" },
    { 316448u, 316448u,      0u, "DW8XLCE - BASE THEME PACK" },
    { 316820u, 316820u, 349940u, "DW8XLCE - BGM PACK" },
    { 316821u, 316821u, 349941u, "DW8XLCE - WALLPAPER PACK" },
    { 316860u, 316860u, 349936u, "DW8XLCE - DW7 ORIGINAL COSTUME PACK 1" },
    { 316861u, 316861u, 349937u, "DW8XLCE - DW7 ORIGINAL COSTUME PACK 2" },
    { 316862u, 316862u, 349938u, "DW8XLCE - DW7 ORIGINAL COSTUME PACK 3" },
    { 316863u, 316863u, 349939u, "DW8XLCE - ORIGINAL COSTUME PACK" },
    { 316864u, 316864u,      0u, "DW8XLCE - WEAPON SYSTEM & UPGRADE PACK" },
    { 316865u, 316865u,      0u, "DW8XLCE - WEAPON SYSTEM PACK" },
    { 316866u, 316866u,      0u, "DW8XLCE - NEW STAGE & ANIMAL PACK" },
    { 316867u, 316867u,      0u, "DW8XLCE - NEW STAGE & CAMP SYMBOL PACK" },
    { 316868u, 316868u,      0u, "DW8XLCE - SOLDIER & OFFICER UNIFORM SET" },
    { 316869u, 316869u,      0u, "DW8XLCE - JAPANESE VOICE OPTION" },
};

_Static_assert(DW8_STEAM_DLC_ROW_COUNT <= 64u, "DLC bitmask must fit in uint64_t");

uint32_t dw8_steam_dlc_count(void) {
    return DW8_STEAM_DLC_ROW_COUNT;
}

const dw8_steam_dlc_entry_t *dw8_steam_dlc_get(uint32_t idx) {
    if (idx >= DW8_STEAM_DLC_ROW_COUNT) {
        return NULL;
    }
    return &k_steam_dlc_rows[idx];
}

const dw8_steam_dlc_entry_t *dw8_steam_dlc_find_by_appid(uint32_t appid) {
    if (appid == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
        if (k_steam_dlc_rows[i].appid == appid) {
            return &k_steam_dlc_rows[i];
        }
    }
    for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
        if (k_steam_dlc_rows[i].legacy_alias != 0u &&
            k_steam_dlc_rows[i].legacy_alias == appid) {
            return &k_steam_dlc_rows[i];
        }
    }
    return NULL;
}

const dw8_steam_dlc_entry_t *dw8_steam_dlc_find_by_res_id(uint32_t res_id) {
    if (res_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < DW8_STEAM_DLC_ROW_COUNT; ++i) {
        if (k_steam_dlc_rows[i].res_id == res_id) {
            return &k_steam_dlc_rows[i];
        }
    }
    return NULL;
}

int dw8_steam_dlc_index_of(const dw8_steam_dlc_entry_t *entry) {
    if (!entry) {
        return -1;
    }
    const dw8_steam_dlc_entry_t *base = &k_steam_dlc_rows[0];
    const dw8_steam_dlc_entry_t *end  = base + DW8_STEAM_DLC_ROW_COUNT;
    if (entry < base || entry >= end) {
        return -1;
    }
    ptrdiff_t diff = entry - base;
    return (int)diff;
}

void dw8_steam_dlc_mask_set(uint64_t *mask, uint32_t idx) {
    if (!mask || idx >= DW8_STEAM_DLC_ROW_COUNT) {
        return;
    }
    const uint64_t bit = (uint64_t)1u << idx;
#if defined(__clang__) || defined(__GNUC__)
    __atomic_fetch_or(mask, bit, __ATOMIC_RELEASE);
#else
    *mask |= bit;
#endif
}

int dw8_steam_dlc_mask_test(uint64_t mask, uint32_t idx) {
    if (idx >= DW8_STEAM_DLC_ROW_COUNT) {
        return 0;
    }
    return (mask & ((uint64_t)1u << idx)) != 0u ? 1 : 0;
}
