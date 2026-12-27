/*
 * runtime/d3d9_bridge/y700_glyphs.c
 *
 * Clean-room Pack-7 button-prompt FNV-1a 64-bit identifier, dynamic guest
 * binding resolver (0x00AAF2C8), and procedural SDF/vector BGRA8888 badge
 * rasterizer for Lenovo Legion Y700 Gen 5 (Touch / Xbox / Original PC).
 */
#include "ui_glyphs.h"
#include "../core/mem.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- Layout preference (default = Y700 Tablet Touch overlay prompts) ---- */
static volatile int g_ui_glyph_layout = -1;

static int clamp_ui_layout(int layout) {
    if (layout == DW8_UI_GLYPH_LAYOUT_XBOX)        return DW8_UI_GLYPH_LAYOUT_XBOX;
    if (layout == DW8_UI_GLYPH_LAYOUT_ORIG)        return DW8_UI_GLYPH_LAYOUT_ORIG;
    if (layout == DW8_UI_GLYPH_LAYOUT_DUALSENSE)   return DW8_UI_GLYPH_LAYOUT_DUALSENSE;
    if (layout == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L) return DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L;
    return DW8_UI_GLYPH_LAYOUT_TOUCH;
}

int dw8_ui_get_glyph_layout(void) {
    int cur = __atomic_load_n(&g_ui_glyph_layout, __ATOMIC_ACQUIRE);
    if (cur < 0) {
        const char *env = getenv("DW8_UI_GLYPH_LAYOUT");
        if (!env || !env[0]) {
            env = getenv("DW8_GLYPH_LAYOUT");
        }
        int init_val = DW8_UI_GLYPH_LAYOUT_TOUCH;
        if (env && env[0]) {
            if (strcasecmp(env, "xbox") == 0 || strcmp(env, "1") == 0) {
                init_val = DW8_UI_GLYPH_LAYOUT_XBOX;
            } else if (strcasecmp(env, "orig") == 0 ||
                       strcasecmp(env, "original") == 0 ||
                       strcmp(env, "2") == 0) {
                init_val = DW8_UI_GLYPH_LAYOUT_ORIG;
            } else if (strcasecmp(env, "dualsense") == 0 ||
                       strcasecmp(env, "ps5") == 0 ||
                       strcasecmp(env, "ps") == 0 ||
                       strcmp(env, "3") == 0) {
                init_val = DW8_UI_GLYPH_LAYOUT_DUALSENSE;
            } else if (strcasecmp(env, "gamesir") == 0 ||
                       strcasecmp(env, "gamesir_x5l") == 0 ||
                       strcasecmp(env, "x5l") == 0 ||
                       strcmp(env, "4") == 0) {
                init_val = DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L;
            }
        }
        __atomic_store_n(&g_ui_glyph_layout, init_val, __ATOMIC_RELEASE);
        cur = init_val;
    }
    return cur;
}

void dw8_ui_set_glyph_layout(int layout) {
    __atomic_store_n(&g_ui_glyph_layout, clamp_ui_layout(layout), __ATOMIC_RELEASE);
}

/* ---- Clean-room FNV-1a 64-bit Pack 7 sprite matcher ---- */
typedef struct {
    uint16_t width;
    uint16_t height;
    int16_t  spr_id;
    uint64_t fnv1a64;
} pack7_hash_entry_t;

static const pack7_hash_entry_t k_pack7_hashes[] = {
    /* Subpart 0 (shared across EN / SC / JP) */
    {  32u, 32u, 114, 0x4B55E2BB119DF1CEULL },
    {  32u, 32u, 115, 0x0AAA2B4725515251ULL },
    {  32u, 32u, 116, 0x09D3FBA946335053ULL },
    {  32u, 32u, 117, 0x8F63D99B60CA96F2ULL },
    {  32u, 32u, 118, 0xB371A90E19303DB3ULL },
    {  32u, 32u, 119, 0xCE2A96E4E2D10BD2ULL },
    {  32u, 32u, 120, 0xB1C911BD385A66EAULL },
    {  64u, 32u, 121, 0xEDF5BF305395F7A0ULL },
    {  64u, 32u, 122, 0x686C8B3AF39E369AULL },
    {  32u, 32u, 123, 0x07B29BBE44981C51ULL },
    { 128u, 32u, 124, 0x35D623E3E2B60E09ULL },
    {  64u, 32u, 125, 0x45D80EB2B4E91CB8ULL },
    {  32u, 32u, 126, 0x69F95B6E527D240EULL },
    {  64u, 32u, 127, 0x9269C156BF0A01B6ULL },
    {  64u, 32u, 128, 0x79D619C8E463AF78ULL },
    {  64u, 32u, 129, 0x40F525362248D758ULL },
    {  64u, 32u, 130, 0x072E5DD50AC1601CULL },
    {  32u, 32u, 131, 0x23DB568516AD3128ULL },
    {  32u, 32u, 132, 0x1EAEA081D74F5E46ULL },
    {  32u, 32u, 133, 0x9F15007C471DE621ULL },
    {  32u, 32u, 134, 0xD04EF5BF97A3B10EULL },
    {  32u, 32u, 135, 0x682DA5CF6178B39DULL },
    {  64u, 32u, 136, 0x3BFC7EE2708C6EC4ULL },
    {  64u, 32u, 137, 0x8513E892732DB95FULL },
    {  64u, 32u, 138, 0x219FA5FAB08F24E8ULL },
    {  64u, 32u, 139, 0x2AC2308EEB66587DULL },
    {  64u, 32u, 140, 0xDD31D07AF0FC43E3ULL },
    {  64u, 32u, 141, 0xB02F1A6F71399691ULL },
    {  64u, 32u, 142, 0x663B3ED9287DFEF6ULL },
    {  64u, 32u, 143, 0x8048C891EF41C7F8ULL },
    {  64u, 32u, 144, 0x73DE3375F304D127ULL },
    {  64u, 32u, 145, 0xF5CBDEE3BA1BECE5ULL },
    {  64u, 32u, 146, 0xA840FDC5529511DBULL },
    {  64u, 32u, 147, 0x814428DAB41A7219ULL },
    {  64u, 32u, 148, 0x65D2D375F99A1D82ULL },
    {  64u, 32u, 149, 0x224B8214A94A4DD2ULL },
    {  64u, 32u, 150, 0x85581E7C5513A5DFULL },
    {  64u, 32u, 151, 0xB3A3D3C52E2D2698ULL },
    {  64u, 32u, 152, 0xB4AF34C68EB82EEDULL },
    {  64u, 32u, 153, 0x2CD92A5E708DB98BULL },
    {  64u, 32u, 154, 0x3F4E41B8B5A39DE7ULL },
    {  64u, 32u, 155, 0x95DE0E4ABD85B590ULL },
    {  64u, 32u, 156, 0x81B8655CAAB8EAD8ULL },
    {  64u, 32u, 157, 0xDD3B3E6FF03E8B5FULL },
    {  64u, 32u, 158, 0x71C01325A7C6703AULL },
    {  64u, 32u, 159, 0x2ADEC6E5E4BCFC70ULL },
    {  64u, 32u, 160, 0x46914D3AAB83806EULL },
    /* Subpart 1 (Traditional Chinese variants for 116..118) */
    {  32u, 32u, 116, 0x4A135F75F9034BCEULL },
    {  32u, 32u, 117, 0x481E4BAA6B82D3A2ULL },
    {  32u, 32u, 118, 0xD10D705E2F95A6D2ULL },
};

int dw8_ui_identify_pack7_tex(uint32_t width, uint32_t height, uint32_t pitch, const void *bgra_pixels) {
    if (!bgra_pixels) return -1;
    if (height != 32u || (width != 32u && width != 64u && width != 128u)) return -1;
    uint32_t row_bytes = width * 4u;
    if (pitch < row_bytes) return -1;

    uint64_t h = 0xCBF29CE484222325ULL;
    const uint8_t *rows = (const uint8_t *)bgra_pixels;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *p = rows + (size_t)y * (size_t)pitch;
        for (uint32_t x = 0; x < row_bytes; ++x) {
            h ^= (uint64_t)p[x];
            h *= 0x100000001B3ULL;
        }
    }

    size_t n = sizeof(k_pack7_hashes) / sizeof(k_pack7_hashes[0]);
    for (size_t i = 0; i < n; ++i) {
        if (k_pack7_hashes[i].width == width &&
            k_pack7_hashes[i].height == height &&
            k_pack7_hashes[i].fnv1a64 == h) {
            return (int)k_pack7_hashes[i].spr_id;
        }
    }
    return -1;
}

/* ---- Dynamic guest binding resolution (0x00AAF2C8) ---- */
static dw8_ui_btn_id_t resolve_di_button_to_btn(uint32_t btn_id) {
    switch (btn_id) {
        case 0u:  return DW8_UI_BTN_SOUTH;
        case 1u:  return DW8_UI_BTN_EAST;
        case 2u:  return DW8_UI_BTN_WEST;
        case 3u:  return DW8_UI_BTN_NORTH;
        case 4u:  return DW8_UI_BTN_L1;
        case 5u:  return DW8_UI_BTN_R1;
        case 6u:  return DW8_UI_BTN_SELECT;
        case 7u:  return DW8_UI_BTN_START;
        case 8u:  return DW8_UI_BTN_L3;
        case 9u:  return DW8_UI_BTN_R3;
        case 10u: return DW8_UI_BTN_L2;
        case 11u: return DW8_UI_BTN_R2;
        default:  return DW8_UI_BTN_NONE;
    }
}

static dw8_ui_btn_id_t resolve_guest_action_btn(int action_idx, dw8_ui_btn_id_t fallback) {
    if (!g_dw8_mem_base || action_idx < 0 || action_idx >= 24) return fallback;

    uint32_t probe_va = GVA(0x00AAF2C8u) + 14u * 0x28u + 0x18u;
    if (rd8(probe_va + 4u) == 0u && rd8(probe_va + 5u) == 0u && rd32(probe_va + 12u) == 0u &&
        rd32(GVA(0x00AAF2C8u) + 8u * 0x28u + 0x18u + 12u) == 0u) {
        return fallback;
    }

    uint32_t entry = GVA(0x00AAF2C8u) + (uint32_t)action_idx * 0x28u + 0x18u;
    uint32_t dev     = rd32(entry + 0u);
    uint8_t  is_axis = rd8(entry + 4u);
    uint8_t  is_pov  = rd8(entry + 5u);
    uint32_t dir     = rd32(entry + 8u);
    uint32_t id      = rd32(entry + 12u);

    if (dev >= 8u) {
        uint32_t alt = GVA(0x00AAF2C8u) + (uint32_t)action_idx * 0x28u + 0x08u;
        uint32_t alt_dev = rd32(alt + 0u);
        if (alt_dev >= 8u) return fallback;
        entry   = alt;
        is_axis = rd8(entry + 4u);
        is_pov  = rd8(entry + 5u);
        dir     = rd32(entry + 8u);
        id      = rd32(entry + 12u);
    }

    if (is_pov) {
        switch (id) {
            case 0u: return DW8_UI_BTN_DPAD_UP;
            case 1u: return DW8_UI_BTN_DPAD_RIGHT;
            case 2u: return DW8_UI_BTN_DPAD_DOWN;
            case 3u: return DW8_UI_BTN_DPAD_LEFT;
            default: return DW8_UI_BTN_DPAD_ALL;
        }
    }
    if (is_axis) {
        if (id == 0u || id == 1u) return DW8_UI_BTN_LS;
        if (id == 2u) return (dir == 0u) ? DW8_UI_BTN_L2 : DW8_UI_BTN_R2;
        if (id == 3u) return DW8_UI_BTN_RS;
        if (id == 4u) return (action_idx == 14 || action_idx == 15) ? DW8_UI_BTN_RS_V : DW8_UI_BTN_RS;
        if (id == 5u) return (action_idx == 16 || action_idx == 17) ? DW8_UI_BTN_RS_H : DW8_UI_BTN_RS;
        return fallback;
    }
    dw8_ui_btn_id_t mapped = resolve_di_button_to_btn(id);
    return (mapped != DW8_UI_BTN_NONE) ? mapped : fallback;
}

dw8_ui_btn_id_t dw8_ui_resolve_sprite_btn(int spr_id, int *out_layout) {
    int layout = dw8_ui_get_glyph_layout();
    if (out_layout) *out_layout = layout;
    if (layout == DW8_UI_GLYPH_LAYOUT_ORIG || spr_id < 114 || spr_id > 160) {
        return DW8_UI_BTN_NONE;
    }

    switch (spr_id) {
        /* UI Navigation & System Prompts */
        case 114: return resolve_guest_action_btn(6, DW8_UI_BTN_EAST);
        case 115: return resolve_guest_action_btn(5, DW8_UI_BTN_SOUTH);
        case 116: return DW8_UI_BTN_DPAD_ALL;
        case 117: return DW8_UI_BTN_DPAD_LR;
        case 118: return DW8_UI_BTN_DPAD_UD;
        case 119: return DW8_UI_BTN_DPAD_DOWN;
        case 120: return DW8_UI_BTN_DPAD_LEFT;
        case 121: return DW8_UI_BTN_L1;
        case 122: return DW8_UI_BTN_L2;
        case 123: return DW8_UI_BTN_DPAD_RIGHT;
        case 124: return DW8_UI_BTN_LS;
        case 125: return DW8_UI_BTN_R1;
        case 126: return DW8_UI_BTN_R2;
        case 127: return DW8_UI_BTN_L3;
        case 128: return DW8_UI_BTN_SELECT;
        case 129: return resolve_guest_action_btn(9, DW8_UI_BTN_NORTH);
        case 130: return DW8_UI_BTN_START;
        case 131: return resolve_guest_action_btn(8, DW8_UI_BTN_WEST);
        case 132: return DW8_UI_BTN_DPAD_UP;
        case 133: return DW8_UI_BTN_R3;
        case 134: return DW8_UI_BTN_NONE;
        case 135: return DW8_UI_BTN_NONE;

        /* In-game Action Prompts */
        case 136: {
            dw8_ui_btn_id_t mv = resolve_guest_action_btn(0, DW8_UI_BTN_LS);
            if (mv >= DW8_UI_BTN_DPAD_ALL && mv <= DW8_UI_BTN_DPAD_RIGHT) return DW8_UI_BTN_DPAD_ALL;
            return (mv == DW8_UI_BTN_NONE) ? DW8_UI_BTN_LS : mv;
        }
        case 137: return resolve_guest_action_btn(0,  DW8_UI_BTN_LS);
        case 138: return resolve_guest_action_btn(1,  DW8_UI_BTN_LS);
        case 139: return resolve_guest_action_btn(2,  DW8_UI_BTN_LS);
        case 140: return resolve_guest_action_btn(3,  DW8_UI_BTN_LS);
        case 141: return resolve_guest_action_btn(8,  DW8_UI_BTN_WEST);
        case 142: return resolve_guest_action_btn(9,  DW8_UI_BTN_NORTH);
        case 143: return resolve_guest_action_btn(6,  DW8_UI_BTN_EAST);
        case 144: return resolve_guest_action_btn(5,  DW8_UI_BTN_SOUTH);
        case 145: return resolve_guest_action_btn(10, DW8_UI_BTN_L1);
        case 146: return resolve_guest_action_btn(11, DW8_UI_BTN_R1);
        case 147: return resolve_guest_action_btn(13, DW8_UI_BTN_R2);
        case 148: return resolve_guest_action_btn(7,  DW8_UI_BTN_L2);
        case 149: {
            dw8_ui_btn_id_t cam = resolve_guest_action_btn(14, DW8_UI_BTN_RS);
            if (cam == DW8_UI_BTN_RS_V || cam == DW8_UI_BTN_RS_H) return DW8_UI_BTN_RS;
            return (cam == DW8_UI_BTN_NONE) ? DW8_UI_BTN_RS : cam;
        }
        case 150: return resolve_guest_action_btn(14, DW8_UI_BTN_RS_V);
        case 151: return resolve_guest_action_btn(15, DW8_UI_BTN_RS_V);
        case 152: return resolve_guest_action_btn(16, DW8_UI_BTN_RS_H);
        case 153: return resolve_guest_action_btn(17, DW8_UI_BTN_RS_H);
        case 154: return resolve_guest_action_btn(4,  DW8_UI_BTN_START);
        case 155: return resolve_guest_action_btn(12, DW8_UI_BTN_SELECT);
        case 156: return resolve_guest_action_btn(18, DW8_UI_BTN_R3);
        case 157: return resolve_guest_action_btn(20, DW8_UI_BTN_DPAD_UP);
        case 158: return resolve_guest_action_btn(22, DW8_UI_BTN_DPAD_DOWN);
        case 159: return resolve_guest_action_btn(23, DW8_UI_BTN_DPAD_LEFT);
        case 160: return resolve_guest_action_btn(21, DW8_UI_BTN_DPAD_RIGHT);
        default:  return DW8_UI_BTN_NONE;
    }
}

/* ---- Procedural SDF + crisp vector glyph rasterizer (BGRA8888) ---- */
typedef struct {
    uint8_t b, g, r, a;
} bgra_u8_t;

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static float smoothstep_aa(float dist_px) {
    return clamp01(0.5f - dist_px);
}

static bgra_u8_t mix_bgra(bgra_u8_t dst, bgra_u8_t src, float alpha) {
    float sa = clamp01(alpha) * ((float)src.a / 255.0f);
    if (sa <= 0.001f) return dst;
    float da = (float)dst.a / 255.0f;
    float out_a = sa + da * (1.0f - sa);
    if (out_a <= 0.001f) {
        bgra_u8_t z = {0, 0, 0, 0};
        return z;
    }
    float inv_a = 1.0f / out_a;
    bgra_u8_t res;
    float fb = (((float)src.b) * sa + ((float)dst.b) * da * (1.0f - sa)) * inv_a;
    float fg = (((float)src.g) * sa + ((float)dst.g) * da * (1.0f - sa)) * inv_a;
    float fr = (((float)src.r) * sa + ((float)dst.r) * da * (1.0f - sa)) * inv_a;
    float fa = out_a * 255.0f;
    res.b = (uint8_t)(fb > 255.0f ? 255.0f : (fb < 0.0f ? 0.0f : fb + 0.5f));
    res.g = (uint8_t)(fg > 255.0f ? 255.0f : (fg < 0.0f ? 0.0f : fg + 0.5f));
    res.r = (uint8_t)(fr > 255.0f ? 255.0f : (fr < 0.0f ? 0.0f : fr + 0.5f));
    res.a = (uint8_t)(fa > 255.0f ? 255.0f : (fa < 0.0f ? 0.0f : fa + 0.5f));
    return res;
}

static float sd_circle(float px, float py, float cx, float cy, float r) {
    float dx = px - cx;
    float dy = py - cy;
    return sqrtf(dx * dx + dy * dy) - r;
}

static float sd_round_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float dx = fabsf(px - cx) - (hx - r);
    float dy = fabsf(py - cy) - (hy - r);
    float mx = dx > 0.0f ? dx : 0.0f;
    float my = dy > 0.0f ? dy : 0.0f;
    float outside = sqrtf(mx * mx + my * my);
    float inside = dx > dy ? dx : dy;
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

static float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static float sd_char(char ch, float px, float py, float cx, float cy, float hw, float hh, float stroke) {
    float x = (px - cx) / hw;
    float y = (py - cy) / hh;
    float scale = (hw < hh ? hw : hh);
    float d = 100.0f;

    switch (ch) {
        case 'A': {
            float d1 = sd_segment(x, y,  0.0f, -0.95f, -0.78f, 0.95f);
            float d2 = sd_segment(x, y,  0.0f, -0.95f,  0.78f, 0.95f);
            float d3 = sd_segment(x, y, -0.45f, 0.28f,  0.45f, 0.28f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case 'B': {
            float d1 = sd_segment(x, y, -0.60f, -0.92f, -0.60f, 0.92f);
            float d2 = sd_segment(x, y, -0.60f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.60f, -0.04f,  0.25f, -0.04f);
            float d4 = sd_segment(x, y, -0.60f,  0.92f,  0.28f,  0.92f);
            float d5 = sd_circle(x, y, 0.22f, -0.48f, 0.44f);
            if (x < 0.22f) d5 = 100.0f;
            float d6 = sd_circle(x, y, 0.26f,  0.44f, 0.48f);
            if (x < 0.26f) d6 = 100.0f;
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (fabsf(d5) < d) d = fabsf(d5);
            if (fabsf(d6) < d) d = fabsf(d6);
            break;
        }
        case 'C': {
            float d1 = sd_segment(x, y,  0.50f, -0.82f, -0.22f, -0.88f);
            float d2 = sd_segment(x, y, -0.22f, -0.88f, -0.54f, -0.35f);
            float d3 = sd_segment(x, y, -0.54f, -0.35f, -0.54f,  0.35f);
            float d4 = sd_segment(x, y, -0.54f,  0.35f, -0.22f,  0.88f);
            float d5 = sd_segment(x, y, -0.22f,  0.88f,  0.50f,  0.82f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case 'E': {
            float d1 = sd_segment(x, y, -0.54f, -0.92f, -0.54f,  0.92f);
            float d2 = sd_segment(x, y, -0.54f, -0.92f,  0.54f, -0.92f);
            float d3 = sd_segment(x, y, -0.54f,  0.00f,  0.38f,  0.00f);
            float d4 = sd_segment(x, y, -0.54f,  0.92f,  0.54f,  0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            break;
        }
        case 'J': {
            float d1 = sd_segment(x, y, -0.22f, -0.92f,  0.56f, -0.92f);
            float d2 = sd_segment(x, y,  0.36f, -0.92f,  0.36f,  0.52f);
            float d3 = sd_segment(x, y,  0.36f,  0.52f,  0.04f,  0.92f);
            float d4 = sd_segment(x, y,  0.04f,  0.92f, -0.44f,  0.82f);
            float d5 = sd_segment(x, y, -0.44f,  0.82f, -0.58f,  0.44f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case 'L': {
            float d1 = sd_segment(x, y, -0.52f, -0.92f, -0.52f, 0.92f);
            float d2 = sd_segment(x, y, -0.52f,  0.92f,  0.58f, 0.92f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'M': {
            float d1 = sd_segment(x, y, -0.68f,  0.92f, -0.68f, -0.92f);
            float d2 = sd_segment(x, y, -0.68f, -0.92f,  0.00f,  0.18f);
            float d3 = sd_segment(x, y,  0.68f, -0.92f,  0.00f,  0.18f);
            float d4 = sd_segment(x, y,  0.68f, -0.92f,  0.68f,  0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            break;
        }
        case 'N': {
            float d1 = sd_segment(x, y, -0.60f,  0.92f, -0.60f, -0.92f);
            float d2 = sd_segment(x, y, -0.60f, -0.92f,  0.60f,  0.92f);
            float d3 = sd_segment(x, y,  0.60f,  0.92f,  0.60f, -0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            break;
        }
        case 'P': {
            float d1 = sd_segment(x, y, -0.58f, -0.92f, -0.58f,  0.92f);
            float d2 = sd_segment(x, y, -0.58f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.58f,  0.02f,  0.22f,  0.02f);
            float d4 = sd_circle(x, y, 0.22f, -0.45f, 0.47f);
            if (x < 0.22f) d4 = 100.0f;
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (fabsf(d4) < d) d = fabsf(d4);
            break;
        }
        case 'R': {
            float d1 = sd_segment(x, y, -0.58f, -0.92f, -0.58f,  0.92f);
            float d2 = sd_segment(x, y, -0.58f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.58f, -0.02f,  0.22f, -0.02f);
            float d4 = sd_circle(x, y, 0.20f, -0.47f, 0.45f);
            if (x < 0.20f) d4 = 100.0f;
            float d5 = sd_segment(x, y, -0.02f, -0.02f, 0.66f, 0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (fabsf(d4) < d) d = fabsf(d4);
            if (d5 < d) d = d5;
            break;
        }
        case 'S': {
            float d1 = sd_segment(x, y,  0.52f, -0.86f, -0.26f, -0.86f);
            float d2 = sd_segment(x, y, -0.26f, -0.86f, -0.54f, -0.44f);
            float d3 = sd_segment(x, y, -0.54f, -0.44f,  0.46f,  0.14f);
            float d4 = sd_segment(x, y,  0.46f,  0.14f,  0.52f,  0.54f);
            float d5 = sd_segment(x, y,  0.52f,  0.54f,  0.22f,  0.90f);
            float d6 = sd_segment(x, y,  0.22f,  0.90f, -0.56f,  0.90f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            if (d6 < d) d = d6;
            break;
        }
        case 'T': {
            float d1 = sd_segment(x, y, -0.68f, -0.92f, 0.68f, -0.92f);
            float d2 = sd_segment(x, y,  0.00f, -0.92f, 0.00f,  0.94f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'U': {
            float d1 = sd_segment(x, y, -0.56f, -0.92f, -0.56f,  0.52f);
            float d2 = sd_segment(x, y,  0.56f, -0.92f,  0.56f,  0.52f);
            float d3 = sd_segment(x, y, -0.56f,  0.52f, -0.24f,  0.92f);
            float d4 = sd_segment(x, y, -0.24f,  0.92f,  0.24f,  0.92f);
            float d5 = sd_segment(x, y,  0.24f,  0.92f,  0.56f,  0.52f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case 'X': {
            float d1 = sd_segment(x, y, -0.72f, -0.92f,  0.72f,  0.92f);
            float d2 = sd_segment(x, y,  0.72f, -0.92f, -0.72f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'Y': {
            float d1 = sd_segment(x, y, -0.72f, -0.92f,  0.0f,  0.02f);
            float d2 = sd_segment(x, y,  0.72f, -0.92f,  0.0f,  0.02f);
            float d3 = sd_segment(x, y,  0.0f,   0.02f,  0.0f,  0.94f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case '1': {
            float d1 = sd_segment(x, y, -0.36f, -0.54f, 0.08f, -0.92f);
            float d2 = sd_segment(x, y,  0.08f, -0.92f, 0.08f,  0.92f);
            float d3 = sd_segment(x, y, -0.45f,  0.92f, 0.50f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case '2': {
            float d1 = sd_segment(x, y, -0.54f, -0.52f, -0.18f, -0.92f);
            float d2 = sd_segment(x, y, -0.18f, -0.92f,  0.36f, -0.92f);
            float d3 = sd_segment(x, y,  0.36f, -0.92f,  0.56f, -0.44f);
            float d4 = sd_segment(x, y,  0.56f, -0.44f, -0.56f,  0.92f);
            float d5 = sd_segment(x, y, -0.56f,  0.92f,  0.58f,  0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case '3': {
            float d1 = sd_segment(x, y, -0.52f, -0.92f, 0.34f, -0.92f);
            float d2 = sd_segment(x, y,  0.34f, -0.92f, 0.56f, -0.46f);
            float d3 = sd_segment(x, y,  0.56f, -0.46f, 0.24f, -0.02f);
            float d4 = sd_segment(x, y, -0.14f, -0.02f, 0.24f, -0.02f);
            float d5 = sd_segment(x, y,  0.24f, -0.02f, 0.58f,  0.46f);
            float d6 = sd_segment(x, y,  0.58f,  0.46f, 0.32f,  0.92f);
            float d7 = sd_segment(x, y,  0.32f,  0.92f, -0.52f, 0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            if (d6 < d) d = d6;
            if (d7 < d) d = d7;
            break;
        }
        default: break;
    }
    return d * scale - stroke;
}

static float sd_text(const char *txt, float px, float py, float cx, float cy,
                     float char_w, float char_h, float spacing, float stroke) {
    size_t len = strlen(txt);
    if (len == 0) return 100.0f;
    float total_w = (float)len * char_w + (float)(len - 1) * spacing;
    float start_x = cx - 0.5f * total_w + 0.5f * char_w;
    float best = 100.0f;
    for (size_t i = 0; i < len; ++i) {
        float lx = start_x + (float)i * (char_w + spacing);
        float d = sd_char(txt[i], px, py, lx, cy, 0.5f * char_w, 0.5f * char_h, stroke);
        if (d < best) best = d;
    }
    return best;
}

static bgra_u8_t face_accent_color(dw8_ui_btn_id_t btn, int layout) {
    if (layout == DW8_UI_GLYPH_LAYOUT_XBOX) {
        switch (btn) {
            case DW8_UI_BTN_SOUTH: { bgra_u8_t c = { 82, 206,  64, 255}; return c; } /* Xbox Green A */
            case DW8_UI_BTN_EAST:  { bgra_u8_t c = { 66,  68, 232, 255}; return c; } /* Xbox Red B */
            case DW8_UI_BTN_WEST:  { bgra_u8_t c = {245, 152,  52, 255}; return c; } /* Xbox Blue X */
            case DW8_UI_BTN_NORTH: { bgra_u8_t c = { 54, 198, 245, 255}; return c; } /* Xbox Yellow Y */
            default: break;
        }
    } else if (layout == DW8_UI_GLYPH_LAYOUT_DUALSENSE) {
        switch (btn) {
            case DW8_UI_BTN_SOUTH: { bgra_u8_t c = {242, 168, 108, 255}; return c; } /* DualSense Cross (Ice Blue) */
            case DW8_UI_BTN_EAST:  { bgra_u8_t c = {104, 104, 248, 255}; return c; } /* DualSense Circle (Coral Red) */
            case DW8_UI_BTN_WEST:  { bgra_u8_t c = {218, 128, 236, 255}; return c; } /* DualSense Square (Orchid Pink) */
            case DW8_UI_BTN_NORTH: { bgra_u8_t c = {148, 224,  96, 255}; return c; } /* DualSense Triangle (Mint Green) */
            default: break;
        }
    } else if (layout == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L) {
        switch (btn) {
            case DW8_UI_BTN_SOUTH: { bgra_u8_t c = { 98, 224, 112, 255}; return c; } /* GameSir X5L A (Lime) */
            case DW8_UI_BTN_EAST:  { bgra_u8_t c = { 76,  86, 244, 255}; return c; } /* GameSir X5L B (Crimson) */
            case DW8_UI_BTN_WEST:  { bgra_u8_t c = {252, 178,  64, 255}; return c; } /* GameSir X5L X (Cobalt) */
            case DW8_UI_BTN_NORTH: { bgra_u8_t c = { 72, 214, 252, 255}; return c; } /* GameSir X5L Y (Gold) */
            default: break;
        }
    } else {
        /* Y700 Tablet Touch Musou button accents (BGRA) */
        switch (btn) {
            case DW8_UI_BTN_WEST:  { bgra_u8_t c = {246, 182,  41, 255}; return c; } /* Normal Attack (Sky Cyan) */
            case DW8_UI_BTN_NORTH: { bgra_u8_t c = { 77, 183, 255, 255}; return c; } /* Charge Attack (Amber) */
            case DW8_UI_BTN_EAST:  { bgra_u8_t c = { 80,  83, 239, 255}; return c; } /* Musou (Crimson) */
            case DW8_UI_BTN_SOUTH: { bgra_u8_t c = {154, 166,  38, 255}; return c; } /* Jump / Confirm (Emerald Teal) */
            default: break;
        }
    }
    bgra_u8_t d = {230, 230, 230, 255};
    return d;
}

static char face_letter(dw8_ui_btn_id_t btn, int layout) {
    if (layout == DW8_UI_GLYPH_LAYOUT_XBOX || layout == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L) {
        switch (btn) {
            case DW8_UI_BTN_SOUTH: return 'A';
            case DW8_UI_BTN_EAST:  return 'B';
            case DW8_UI_BTN_WEST:  return 'X';
            case DW8_UI_BTN_NORTH: return 'Y';
            default: return '?';
        }
    }
    if (layout == DW8_UI_GLYPH_LAYOUT_DUALSENSE) {
        switch (btn) {
            case DW8_UI_BTN_SOUTH: return 'X'; /* Cross */
            case DW8_UI_BTN_EAST:  return 'C'; /* Circle */
            case DW8_UI_BTN_WEST:  return 'S'; /* Square */
            case DW8_UI_BTN_NORTH: return 'T'; /* Triangle */
            default: return '?';
        }
    }
    /* DW8_UI_GLYPH_LAYOUT_TOUCH: Musou Touch Action Polarity */
    switch (btn) {
        case DW8_UI_BTN_WEST:  return 'N'; /* Normal Attack */
        case DW8_UI_BTN_NORTH: return 'C'; /* Charge Attack */
        case DW8_UI_BTN_EAST:  return 'M'; /* Musou / Cancel */
        case DW8_UI_BTN_SOUTH: return 'J'; /* Jump / Confirm */
        default: return '?';
    }
}

void dw8_ui_render_glyph_bgra(dw8_ui_btn_id_t btn, int layout, uint32_t width, uint32_t height, uint8_t *out_bgra) {
    if (!out_bgra || width == 0u || height == 0u) return;
    memset(out_bgra, 0, (size_t)width * (size_t)height * 4u);
    if (btn <= DW8_UI_BTN_NONE || btn >= DW8_UI_BTN_COUNT) return;
    if (layout == DW8_UI_GLYPH_LAYOUT_ORIG) return;

    float fw = (float)width;
    float fh = (float)height;
    float cx = fw * 0.5f;
    float cy = fh * 0.5f;
    float s  = (fw < fh) ? fw : fh;

    const bgra_u8_t kDrop     = {  0,   0,   0, 175};
    const bgra_u8_t kCapDark  = { 38,  34,  34, 248};
    const bgra_u8_t kCapInner = { 56,  52,  52, 255};
    const bgra_u8_t kRimLight = {196, 200, 206, 255};
    const bgra_u8_t kWhite    = {248, 248, 252, 255};
    const bgra_u8_t kDpadDim  = { 72,  70,  72, 255};
    const bgra_u8_t kDpadHi   = { 90, 220, 255, 255};
    const bgra_u8_t kStickHi  = {235, 195,  96, 255};

    for (uint32_t y = 0; y < height; ++y) {
        float py = (float)y + 0.5f;
        uint8_t *row = out_bgra + (size_t)y * (size_t)width * 4u;

        for (uint32_t x = 0; x < width; ++x) {
            float px = (float)x + 0.5f;
            bgra_u8_t col = {0, 0, 0, 0};

            if (btn >= DW8_UI_BTN_SOUTH && btn <= DW8_UI_BTN_NORTH) {
                float r_outer = s * 0.43f;
                float d_sh = sd_circle(px, py - 1.1f, cx, cy, r_outer + 0.6f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_base = sd_circle(px, py, cx, cy, r_outer);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_base));

                bgra_u8_t accent = face_accent_color(btn, layout);
                float d_ring = fabsf(sd_circle(px, py, cx, cy, r_outer * 0.84f)) - 1.05f;
                col = mix_bgra(col, accent, smoothstep_aa(d_ring));

                char ch[2] = { face_letter(btn, layout), '\0' };
                float d_glyph = sd_text(ch, px, py, cx, cy, s * 0.34f, s * 0.42f, 0.0f, s * 0.055f);
                col = mix_bgra(col, accent, smoothstep_aa(d_glyph));
                float d_core = d_glyph + 0.35f;
                col = mix_bgra(col, kWhite, smoothstep_aa(d_core) * 0.85f);

            } else if (btn == DW8_UI_BTN_L1 || btn == DW8_UI_BTN_R1 ||
                       btn == DW8_UI_BTN_L2 || btn == DW8_UI_BTN_R2) {
                const char *lbl = "L1";
                if (layout == DW8_UI_GLYPH_LAYOUT_XBOX || layout == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L) {
                    if      (btn == DW8_UI_BTN_L1) lbl = "LB";
                    else if (btn == DW8_UI_BTN_R1) lbl = "RB";
                    else if (btn == DW8_UI_BTN_L2) lbl = "LT";
                    else                           lbl = "RT";
                } else {
                    if      (btn == DW8_UI_BTN_L1) lbl = "L1";
                    else if (btn == DW8_UI_BTN_R1) lbl = "R1";
                    else if (btn == DW8_UI_BTN_L2) lbl = "L2";
                    else                           lbl = "R2";
                }
                int is_trig = (btn == DW8_UI_BTN_L2 || btn == DW8_UI_BTN_R2);
                float pw = (fw >= 52.0f) ? (s * 1.44f) : (s * 0.88f);
                float ph = is_trig ? (s * 0.80f) : (s * 0.68f);
                float cr = is_trig ? (s * 0.22f) : (s * 0.16f);

                float d_sh = sd_round_box(px, py - 1.1f, cx, cy, pw * 0.5f + 0.5f, ph * 0.5f + 0.5f, cr);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_box = sd_round_box(px, py, cx, cy, pw * 0.5f, ph * 0.5f, cr);
                col = mix_bgra(col, is_trig ? kCapInner : kCapDark, smoothstep_aa(d_box));

                float d_rim = fabsf(d_box + 1.0f) - 0.7f;
                bgra_u8_t rim = is_trig ? kDpadHi : kRimLight;
                col = mix_bgra(col, rim, smoothstep_aa(d_rim) * 0.85f);

                float cw  = (fw >= 52.0f) ? (s * 0.34f) : (s * 0.24f);
                float chh = s * 0.38f;
                float sp  = (fw >= 52.0f) ? (s * 0.08f) : (s * 0.04f);
                float d_txt = sd_text(lbl, px, py, cx, cy, cw, chh, sp, s * 0.045f);
                col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));

            } else if (btn == DW8_UI_BTN_SELECT || btn == DW8_UI_BTN_START) {
                int is_start = (btn == DW8_UI_BTN_START);
                float pw = (fw >= 52.0f) ? (s * 1.66f) : (s * 0.88f);
                float ph = s * 0.64f;
                float d_sh = sd_round_box(px, py - 1.1f, cx, cy, pw * 0.5f + 0.5f, ph * 0.5f + 0.5f, ph * 0.45f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_box = sd_round_box(px, py, cx, cy, pw * 0.5f, ph * 0.5f, ph * 0.45f);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_box));
                float d_rim = fabsf(d_box + 0.9f) - 0.65f;
                col = mix_bgra(col, kRimLight, smoothstep_aa(d_rim) * 0.75f);

                if (fw >= 52.0f) {
                    const char *lbl;
                    if (layout == DW8_UI_GLYPH_LAYOUT_TOUCH) {
                        lbl = is_start ? "PAU" : "MAP";
                    } else if (layout == DW8_UI_GLYPH_LAYOUT_DUALSENSE) {
                        lbl = is_start ? "OPT" : "SHR";
                    } else {
                        lbl = is_start ? "START" : "SEL";
                    }
                    float cw = (strlen(lbl) >= 5u) ? (s * 0.20f) : (s * 0.28f);
                    float sp = (strlen(lbl) >= 5u) ? (s * 0.04f) : (s * 0.06f);
                    float d_txt = sd_text(lbl, px, py, cx, cy, cw, s * 0.30f, sp, s * 0.036f);
                    col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));
                } else if (is_start) {
                    float ax = cx - s * 0.14f, bx = cx + s * 0.18f;
                    float ty = cy - s * 0.16f, by = cy + s * 0.16f;
                    float d1 = sd_segment(px, py, ax, ty, bx, cy);
                    float d2 = sd_segment(px, py, ax, by, bx, cy);
                    float d3 = sd_segment(px, py, ax, ty, ax, by);
                    float dt = d1 < d2 ? d1 : d2;
                    if (d3 < dt) dt = d3;
                    col = mix_bgra(col, kWhite, smoothstep_aa(dt - 1.2f));
                } else {
                    float d1 = fabsf(sd_round_box(px, py, cx - s * 0.06f, cy - s * 0.04f, s * 0.14f, s * 0.11f, 0.5f)) - 0.75f;
                    float d2 = fabsf(sd_round_box(px, py, cx + s * 0.07f, cy + s * 0.05f, s * 0.14f, s * 0.11f, 0.5f)) - 0.75f;
                    float dt = d1 < d2 ? d1 : d2;
                    col = mix_bgra(col, kWhite, smoothstep_aa(dt));
                }

            } else if (btn >= DW8_UI_BTN_L3 && btn <= DW8_UI_BTN_RS_H) {
                float r_outer = s * 0.43f;
                float d_sh = sd_circle(px, py - 1.1f, cx, cy, r_outer + 0.6f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_base = sd_circle(px, py, cx, cy, r_outer);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_base));

                int is_click = (btn == DW8_UI_BTN_L3 || btn == DW8_UI_BTN_R3);
                float d_well = fabsf(sd_circle(px, py, cx, cy, r_outer * 0.85f)) - 0.95f;
                col = mix_bgra(col, is_click ? kDpadHi : kStickHi, smoothstep_aa(d_well));

                const char *lbl = "LS";
                if      (btn == DW8_UI_BTN_L3) lbl = "L3";
                else if (btn == DW8_UI_BTN_R3) lbl = "R3";
                else if (btn == DW8_UI_BTN_RS || btn == DW8_UI_BTN_RS_V || btn == DW8_UI_BTN_RS_H) lbl = "RS";

                float d_txt = sd_text(lbl, px, py, cx, cy, s * 0.22f, s * 0.30f, s * 0.04f, s * 0.040f);
                col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));

                if (btn == DW8_UI_BTN_RS_V) {
                    float du = sd_segment(px, py, cx, cy - s * 0.44f, cx, cy - s * 0.29f);
                    float dd = sd_segment(px, py, cx, cy + s * 0.29f, cx, cy + s * 0.44f);
                    col = mix_bgra(col, kDpadHi, smoothstep_aa((du < dd ? du : dd) - 1.1f));
                } else if (btn == DW8_UI_BTN_RS_H) {
                    float dl = sd_segment(px, py, cx - s * 0.44f, cy, cx - s * 0.29f, cy);
                    float dr = sd_segment(px, py, cx + s * 0.29f, cy, cx + s * 0.44f, cy);
                    col = mix_bgra(col, kDpadHi, smoothstep_aa((dl < dr ? dl : dr) - 1.1f));
                }

            } else {
                float r_bg = s * 0.44f;
                float d_bg = sd_circle(px, py, cx, cy, r_bg);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_bg) * 0.65f);

                float arm_l = s * 0.38f;
                float arm_w = s * 0.135f;
                float d_h = sd_round_box(px, py, cx, cy, arm_l, arm_w, s * 0.04f);
                float d_v = sd_round_box(px, py, cx, cy, arm_w, arm_l, s * 0.04f);
                float d_cross = d_h < d_v ? d_h : d_v;
                col = mix_bgra(col, kDpadDim, smoothstep_aa(d_cross));

                int hi_up    = (btn == DW8_UI_BTN_DPAD_ALL || btn == DW8_UI_BTN_DPAD_UD || btn == DW8_UI_BTN_DPAD_UP);
                int hi_down  = (btn == DW8_UI_BTN_DPAD_ALL || btn == DW8_UI_BTN_DPAD_UD || btn == DW8_UI_BTN_DPAD_DOWN);
                int hi_left  = (btn == DW8_UI_BTN_DPAD_ALL || btn == DW8_UI_BTN_DPAD_LR || btn == DW8_UI_BTN_DPAD_LEFT);
                int hi_right = (btn == DW8_UI_BTN_DPAD_ALL || btn == DW8_UI_BTN_DPAD_LR || btn == DW8_UI_BTN_DPAD_RIGHT);

                float d_arm = 100.0f;
                if (hi_up) {
                    float d = sd_round_box(px, py, cx, cy - s * 0.23f, arm_w * 0.78f, s * 0.13f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_down) {
                    float d = sd_round_box(px, py, cx, cy + s * 0.23f, arm_w * 0.78f, s * 0.13f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_left) {
                    float d = sd_round_box(px, py, cx - s * 0.23f, cy, s * 0.13f, arm_w * 0.78f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_right) {
                    float d = sd_round_box(px, py, cx + s * 0.23f, cy, s * 0.13f, arm_w * 0.78f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                col = mix_bgra(col, kDpadHi, smoothstep_aa(d_arm));
            }

            row[x * 4u + 0u] = col.b;
            row[x * 4u + 1u] = col.g;
            row[x * 4u + 2u] = col.r;
            row[x * 4u + 3u] = col.a;
        }
    }
}
