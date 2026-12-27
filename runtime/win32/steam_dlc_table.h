/*
 * runtime/win32/steam_dlc_table.h
 *
 * SteamDB-verified 21-row DLC table for DW8XLCE (Steam AppID 278080),
 * preserving lookup compatibility for legacy DW8E alias IDs (349930..349941).
 * Pure read-only table + 64-bit bitmask helpers; thread-safe, zero pipe calls.
 */
#ifndef DW8_STEAM_DLC_TABLE_H
#define DW8_STEAM_DLC_TABLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_STEAM_BASE_APP_ID   278080u
#define DW8_STEAM_DLC_ROW_COUNT 21u

typedef struct {
    uint32_t    appid;        /* Official SteamDB AppID for DW8XLCE (278080) */
    uint32_t    res_id;       /* Manifest ID: RES/<res_id><E|T|S|J>.bin */
    uint32_t    legacy_alias; /* Legacy fallback AppID (349930..349941), or 0 */
    const char *name;         /* Official SteamDB DLC name */
} dw8_steam_dlc_entry_t;

/* Total number of DLC rows (always 21). */
uint32_t dw8_steam_dlc_count(void);

/* Bounds-checked row lookup (returns NULL when idx >= 21). */
const dw8_steam_dlc_entry_t *dw8_steam_dlc_get(uint32_t idx);

/* Look up by official SteamDB AppID or legacy 349930..349941 alias. */
const dw8_steam_dlc_entry_t *dw8_steam_dlc_find_by_appid(uint32_t appid);

/* Look up by RES manifest resource ID. */
const dw8_steam_dlc_entry_t *dw8_steam_dlc_find_by_res_id(uint32_t res_id);

/* Return 0-based row index for an entry pointer from this table, or -1. */
int dw8_steam_dlc_index_of(const dw8_steam_dlc_entry_t *entry);

/* 64-bit DLC bitmask helpers (bounds-checked to idx < 21). */
void dw8_steam_dlc_mask_set(uint64_t *mask, uint32_t idx);
int  dw8_steam_dlc_mask_test(uint64_t mask, uint32_t idx);

#ifdef __cplusplus
}
#endif

#endif /* DW8_STEAM_DLC_TABLE_H */
