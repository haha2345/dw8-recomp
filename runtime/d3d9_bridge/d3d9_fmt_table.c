/*
 * runtime/d3d9_bridge/d3d9_fmt_table.c
 *
 * Authoritative D3D9 format metadata table and overflow-safe pitch/offset math.
 * Fixes NEW-B15:
 *   - D3DFMT_G16R16F (112) = 4 B (2xFP16, previously miscomputed as 2 B)
 *   - D3DFMT_R16F (111)    = 2 B (previously defaulted to 4 B in vk_adreno)
 *   - D3DFMT_G32R32F (115) = 8 B (previously defaulted to 4 B in vk_adreno)
 */
#include "d3d9_fmt_table.h"

#include <limits.h>

static const dw8_d3d9_fmt_info_t k_fmt_table[] = {
    /* Numeric color / luminance / bump / float formats */
    { DW8_D3DFMT_R8G8B8,        "R8G8B8",        1, 1,  3, 0, 0, 0, 0, 0, DW8_VK_FMT_B8G8R8_UNORM },
    { DW8_D3DFMT_A8R8G8B8,      "A8R8G8B8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_B8G8R8A8_UNORM },
    { DW8_D3DFMT_X8R8G8B8,      "X8R8G8B8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_B8G8R8A8_UNORM },
    { DW8_D3DFMT_R5G6B5,        "R5G6B5",        1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R5G6B5_UNORM_PACK16 },
    { DW8_D3DFMT_X1R5G5B5,      "X1R5G5B5",      1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_A1R5G5B5_UNORM_PACK16 },
    { DW8_D3DFMT_A1R5G5B5,      "A1R5G5B5",      1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_A1R5G5B5_UNORM_PACK16 },
    { DW8_D3DFMT_A4R4G4B4,      "A4R4G4B4",      1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_B4G4R4A4_UNORM_PACK16 },
    { DW8_D3DFMT_R3G3B2,        "R3G3B2",        1, 1,  1, 0, 0, 0, 0, 0, DW8_VK_FMT_UNDEFINED },
    { DW8_D3DFMT_A8,            "A8",            1, 1,  1, 0, 0, 0, 0, 0, DW8_VK_FMT_R8_UNORM },
    { DW8_D3DFMT_A8R3G3B2,      "A8R3G3B2",      1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_UNDEFINED },
    { DW8_D3DFMT_X4R4G4B4,      "X4R4G4B4",      1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_B4G4R4A4_UNORM_PACK16 },
    { DW8_D3DFMT_A2B10G10R10,   "A2B10G10R10",   1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_A2B10G10R10_UNORM_PACK32 },
    { DW8_D3DFMT_A8B8G8R8,      "A8B8G8R8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8B8A8_UNORM },
    { DW8_D3DFMT_X8B8G8R8,      "X8B8G8R8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8B8A8_UNORM },
    { DW8_D3DFMT_G16R16,        "G16R16",        1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16_UNORM },
    { DW8_D3DFMT_A2R10G10B10,   "A2R10G10B10",   1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_A2R10G10B10_UNORM_PACK32 },
    { DW8_D3DFMT_A16B16G16R16,  "A16B16G16R16",  1, 1,  8, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16B16A16_UNORM },
    { DW8_D3DFMT_A8P8,          "A8P8",          1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_UNDEFINED },
    { DW8_D3DFMT_P8,            "P8",            1, 1,  1, 0, 0, 0, 0, 0, DW8_VK_FMT_R8_UNORM },
    { DW8_D3DFMT_L8,            "L8",            1, 1,  1, 0, 0, 0, 0, 0, DW8_VK_FMT_R8_UNORM },
    { DW8_D3DFMT_A8L8,          "A8L8",          1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8_UNORM },
    { DW8_D3DFMT_A4L4,          "A4L4",          1, 1,  1, 0, 0, 0, 0, 0, DW8_VK_FMT_R4G4_UNORM_PACK8 },
    { DW8_D3DFMT_V8U8,          "V8U8",          1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8_SNORM },
    { DW8_D3DFMT_L6V5U5,        "L6V5U5",        1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_UNDEFINED },
    { DW8_D3DFMT_X8L8V8U8,      "X8L8V8U8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8B8A8_SNORM },
    { DW8_D3DFMT_Q8W8V8U8,      "Q8W8V8U8",      1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8B8A8_SNORM },
    { DW8_D3DFMT_V16U16,        "V16U16",        1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16_SNORM },
    /* Depth / stencil / L16 */
    { DW8_D3DFMT_D16_LOCKABLE,  "D16_LOCKABLE",  1, 1,  2, 0, 1, 0, 0, 0, DW8_VK_FMT_D16_UNORM },
    { DW8_D3DFMT_D32,           "D32",           1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_D32_SFLOAT },
    { DW8_D3DFMT_D15S1,         "D15S1",         1, 1,  2, 0, 1, 0, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    { DW8_D3DFMT_D24S8,         "D24S8",         1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    { DW8_D3DFMT_D24X8,         "D24X8",         1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_X8_D24_UNORM_PACK32 },
    { DW8_D3DFMT_D24X4S4,       "D24X4S4",       1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    { DW8_D3DFMT_D16,           "D16",           1, 1,  2, 0, 1, 0, 0, 0, DW8_VK_FMT_D16_UNORM },
    { DW8_D3DFMT_L16,           "L16",           1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R16_UNORM },
    { DW8_D3DFMT_D32F_LOCKABLE, "D32F_LOCKABLE", 1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_D32_SFLOAT },
    { DW8_D3DFMT_D24FS8,        "D24FS8",        1, 1,  4, 0, 1, 0, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    /* Signed / float / compressed-normal numeric formats */
    { DW8_D3DFMT_Q16W16V16U16,  "Q16W16V16U16",  1, 1,  8, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16B16A16_SNORM },
    { DW8_D3DFMT_R16F,          "R16F",          1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R16_SFLOAT },
    { DW8_D3DFMT_G16R16F,       "G16R16F",       1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16_SFLOAT },
    { DW8_D3DFMT_A16B16G16R16F, "A16B16G16R16F", 1, 1,  8, 0, 0, 0, 0, 0, DW8_VK_FMT_R16G16B16A16_SFLOAT },
    { DW8_D3DFMT_R32F,          "R32F",          1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_R32_SFLOAT },
    { DW8_D3DFMT_G32R32F,       "G32R32F",       1, 1,  8, 0, 0, 0, 0, 0, DW8_VK_FMT_R32G32_SFLOAT },
    { DW8_D3DFMT_A32B32G32R32F, "A32B32G32R32F", 1, 1, 16, 0, 0, 0, 0, 0, DW8_VK_FMT_R32G32B32A32_SFLOAT },
    { DW8_D3DFMT_CxV8U8,        "CxV8U8",        1, 1,  2, 0, 0, 0, 0, 0, DW8_VK_FMT_R8G8_SNORM },
    /* FourCC BC1-BC5 compressed formats */
    { DW8_D3DFMT_DXT1,          "DXT1",          4, 4,  8, 1, 0, 0, 0, 0, DW8_VK_FMT_BC1_RGBA_UNORM_BLOCK },
    { DW8_D3DFMT_DXT2,          "DXT2",          4, 4, 16, 1, 0, 0, 0, 0, DW8_VK_FMT_BC2_UNORM_BLOCK },
    { DW8_D3DFMT_DXT3,          "DXT3",          4, 4, 16, 1, 0, 0, 0, 0, DW8_VK_FMT_BC2_UNORM_BLOCK },
    { DW8_D3DFMT_DXT4,          "DXT4",          4, 4, 16, 1, 0, 0, 0, 0, DW8_VK_FMT_BC3_UNORM_BLOCK },
    { DW8_D3DFMT_DXT5,          "DXT5",          4, 4, 16, 1, 0, 0, 0, 0, DW8_VK_FMT_BC3_UNORM_BLOCK },
    { DW8_D3DFMT_ATI1,          "ATI1",          4, 4,  8, 1, 0, 0, 0, 0, DW8_VK_FMT_BC4_UNORM_BLOCK },
    { DW8_D3DFMT_ATI2,          "ATI2",          4, 4, 16, 1, 0, 0, 1, 0, DW8_VK_FMT_BC5_UNORM_BLOCK },
    /* FourCC depth-texture and NULL render-target formats */
    { DW8_D3DFMT_INTZ,          "INTZ",          1, 1,  4, 0, 1, 1, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    { DW8_D3DFMT_DF16,          "DF16",          1, 1,  2, 0, 1, 1, 0, 0, DW8_VK_FMT_D16_UNORM },
    { DW8_D3DFMT_DF24,          "DF24",          1, 1,  4, 0, 1, 1, 0, 0, DW8_VK_FMT_X8_D24_UNORM_PACK32 },
    { DW8_D3DFMT_RAWZ,          "RAWZ",          1, 1,  4, 0, 1, 1, 0, 0, DW8_VK_FMT_D24_UNORM_S8_UINT },
    { DW8_D3DFMT_NULL,          "NULL",          1, 1,  4, 0, 0, 0, 0, 0, DW8_VK_FMT_B8G8R8A8_UNORM },
};

static const size_t k_fmt_table_count = sizeof(k_fmt_table) / sizeof(k_fmt_table[0]);

static const dw8_d3d9_fmt_info_t k_fmt_fallback_4bpp = {
    0u, "UNKNOWN_4BPP", 1, 1, 4, 0, 0, 0, 0, 0, DW8_VK_FMT_B8G8R8A8_UNORM
};

static const dw8_d3d9_fmt_info_t *fmt_lookup_or_fallback(uint32_t d3d_fmt) {
    const dw8_d3d9_fmt_info_t *info = dw8_d3d9_fmt_lookup(d3d_fmt);
    return info ? info : &k_fmt_fallback_4bpp;
}

static uint64_t div_ceil_u64(uint32_t value, uint8_t block) {
    const uint64_t b = block ? (uint64_t)block : 1u;
    return ((uint64_t)value + (b - 1u)) / b;
}

const dw8_d3d9_fmt_info_t *dw8_d3d9_fmt_lookup(uint32_t d3d_fmt) {
    for (size_t i = 0; i < k_fmt_table_count; ++i) {
        if (k_fmt_table[i].d3d_fmt == d3d_fmt) {
            return &k_fmt_table[i];
        }
    }
    return NULL;
}

const dw8_d3d9_fmt_info_t *dw8_d3d9_fmt_table_data(size_t *out_count) {
    if (out_count) {
        *out_count = k_fmt_table_count;
    }
    return k_fmt_table;
}

uint32_t dw8_d3d9_fmt_row_pitch(uint32_t d3d_fmt, uint32_t w) {
    if (w == 0u) return 0u;
    const dw8_d3d9_fmt_info_t *info = fmt_lookup_or_fallback(d3d_fmt);
    const uint64_t bx = div_ceil_u64(w, info->block_w);
    if (bx > (uint64_t)UINT32_MAX / (uint64_t)info->block_bytes) {
        return 0u;
    }
    return (uint32_t)(bx * (uint64_t)info->block_bytes);
}

uint64_t dw8_d3d9_fmt_slice_pitch(uint32_t d3d_fmt, uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u) return 0u;
    const dw8_d3d9_fmt_info_t *info = fmt_lookup_or_fallback(d3d_fmt);
    const uint64_t bx = div_ceil_u64(w, info->block_w);
    const uint64_t by = div_ceil_u64(h, info->block_h);
    if (bx > UINT64_MAX / (uint64_t)info->block_bytes) {
        return UINT64_MAX;
    }
    const uint64_t row = bx * (uint64_t)info->block_bytes;
    if (by > UINT64_MAX / row) {
        return UINT64_MAX;
    }
    return row * by;
}

uint64_t dw8_d3d9_fmt_byte_offset(uint32_t d3d_fmt, uint32_t left, uint32_t top,
                                  uint32_t slice, uint32_t row_pitch,
                                  uint32_t slice_pitch) {
    const dw8_d3d9_fmt_info_t *info = fmt_lookup_or_fallback(d3d_fmt);
    const uint64_t bw = info->block_w ? (uint64_t)info->block_w : 1u;
    const uint64_t bh = info->block_h ? (uint64_t)info->block_h : 1u;

    const uint64_t slice_off = (uint64_t)slice * (uint64_t)slice_pitch;
    const uint64_t row_off   = ((uint64_t)top / bh) * (uint64_t)row_pitch;
    const uint64_t col_off   = ((uint64_t)left / bw) * (uint64_t)info->block_bytes;

    if (slice_off > UINT64_MAX - row_off) return UINT64_MAX;
    const uint64_t sum0 = slice_off + row_off;
    if (sum0 > UINT64_MAX - col_off) return UINT64_MAX;
    return sum0 + col_off;
}

uint64_t dw8_d3d9_fmt_level_bytes(uint32_t d3d_fmt, uint32_t w, uint32_t h,
                                  uint32_t d) {
    if (w == 0u || h == 0u) return 0u;
    const uint64_t slice_bytes = dw8_d3d9_fmt_slice_pitch(d3d_fmt, w, h);
    const uint64_t eff_d = d ? (uint64_t)d : 1u;
    if (slice_bytes > UINT64_MAX / eff_d) {
        return UINT64_MAX;
    }
    return slice_bytes * eff_d;
}
