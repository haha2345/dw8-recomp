/*
 * patches/dw8/dw8_ui_keyconfig_patch.cpp
 *
 * Game-specific patch Layer 3 (dw8_patches): Launch.exe Key Config row label
 * formatter override (0x009C1380, __cdecl), extracted from runtime/core/dispatch.c
 * to keep Layer 2 x86_librecomp 100% free of game headers (ui_glyphs.h) and
 * hardcoded game data VAs (0x00D28F20).
 */
#include "../../runtime/core/dispatch.h"
#include "../../runtime/core/dw8_abi.h"
#include "../../runtime/core/mem.h"
#include "../../runtime/d3d9_bridge/ui_glyphs.h"

#include <cstdio>
#include <cstring>

namespace {

constexpr uint32_t kKeyConfigFmtVA     = 0x009C1380u;
constexpr uint32_t kKeyConfigScratchVA = 0x00D28F20u;

dw8_lifted_fn g_orig_key_config_fmt = nullptr;

} /* namespace */

extern "C" {

void dw8_key_config_format_override(CPU *c) {
    if (DW8_UNLIKELY(g_dw8_force_orig)) {
        if (!g_orig_key_config_fmt) {
            g_orig_key_config_fmt = dw8_dispatch_find_lifted(kKeyConfigFmtVA);
        }
        if (g_orig_key_config_fmt) {
            g_orig_key_config_fmt(c);
            return;
        }
    }

    int layout = dw8_rp6_get_glyph_layout();
    uint32_t entry_va = DW8_ARG(c, 0);
    uint32_t out_ptr  = DW8_ARG(c, 1);

    if (layout != DW8_GLYPH_LAYOUT_ORIG && entry_va && out_ptr && g_dw8_mem_base) {
        uint32_t dev = rd32(entry_va + 0u);
        if (dev < 8u) {
            uint8_t  is_axis = rd8(entry_va + 4u);
            uint8_t  is_pov  = rd8(entry_va + 5u);
            uint32_t dir     = rd32(entry_va + 8u);
            uint32_t id      = rd32(entry_va + 12u);

            const char *lbl = nullptr;
            char fallback[32];
            int xbox = (layout == DW8_UI_GLYPH_LAYOUT_XBOX || layout == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L);
            int ds   = (layout == DW8_UI_GLYPH_LAYOUT_DUALSENSE);

            if (is_pov) {
                switch (id) {
                    case 0u: lbl = "D-Pad Up"; break;
                    case 1u: lbl = "D-Pad Right"; break;
                    case 2u: lbl = "D-Pad Down"; break;
                    case 3u: lbl = "D-Pad Left"; break;
                    default: lbl = "D-Pad"; break;
                }
            } else if (is_axis) {
                switch (id) {
                    case 0u: lbl = dir ? "LS Left" : "LS Right"; break;
                    case 1u: lbl = dir ? "LS Up"   : "LS Down";  break;
                    case 2u: lbl = xbox ? (dir ? "RT" : "LT") : (dir ? "R2" : "L2"); break;
                    case 3u: lbl = dir ? "RS Left" : "RS Right"; break;
                    case 4u: lbl = dir ? "RS Up"   : "RS Down";  break;
                    case 5u: lbl = dir ? "RS Left" : "RS Right"; break;
                    default:
                        std::snprintf(fallback, sizeof(fallback), "Axis%u%s", id, dir ? "-" : "+");
                        lbl = fallback;
                        break;
                }
            } else {
                static const char *const kRetroNames[12] = {
                    "B", "A", "Y", "X", "L1", "R1", "Select", "Start", "L3", "R3", "L2", "R2"
                };
                static const char *const kXboxNames[12] = {
                    "A", "B", "X", "Y", "LB", "RB", "Back", "Start", "L3", "R3", "LT", "RT"
                };
                static const char *const kDualSenseNames[12] = {
                    "Cross", "Circle", "Square", "Triangle", "L1", "R1", "Share", "Options", "L3", "R3", "L2", "R2"
                };
                if (id < 12u) {
                    lbl = ds ? kDualSenseNames[id] : (xbox ? kXboxNames[id] : kRetroNames[id]);
                } else {
                    std::snprintf(fallback, sizeof(fallback), "B%u", id + 1u);
                    lbl = fallback;
                }
            }

            char *dst = reinterpret_cast<char *>(DW8_PTR(GVA(kKeyConfigScratchVA)));
            std::memset(dst, 0, 0x400u);
            if (dev > 0u) {
                std::snprintf(dst, 0x400u, "%uP %s", dev + 1u, lbl);
            } else {
                std::snprintf(dst, 0x400u, "%s", lbl);
            }
            wr32(out_ptr, GVA(kKeyConfigScratchVA));
            DW8_RET_CDECL_VOID(c);
            return;
        }
    }

    if (!g_orig_key_config_fmt) {
        g_orig_key_config_fmt = dw8_dispatch_find_lifted(kKeyConfigFmtVA);
    }
    if (g_orig_key_config_fmt) {
        g_orig_key_config_fmt(c);
        return;
    }
    if (out_ptr && g_dw8_mem_base) {
        wr8(GVA(kKeyConfigScratchVA), 0u);
        wr32(out_ptr, GVA(kKeyConfigScratchVA));
    }
    DW8_RET_CDECL_VOID(c);
}

void dw8_patches_on_dispatch_init(void) {
    g_orig_key_config_fmt = dw8_dispatch_find_lifted(kKeyConfigFmtVA);
    if (!g_dw8_force_orig) {
        dw8_dispatch_override_lifted(kKeyConfigFmtVA, dw8_key_config_format_override);
    }
}

} /* extern "C" */
