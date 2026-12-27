/*
 * runtime/d3d9_bridge/d3d9_fmt_table.h
 *
 * Authoritative D3D9 format metadata table and overflow-safe geometry helpers.
 * Intentionally avoids including <vulkan/vulkan.h>; vk_fmt holds exact VkFormat
 * integer enum values from vulkan_core.h so plain C translation units stay clean.
 */
#ifndef DW8_D3D9_FMT_TABLE_H
#define DW8_D3D9_FMT_TABLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_D3DFMT_MAKEFOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

/* Standard D3DFMT numeric codes */
#define DW8_D3DFMT_R8G8B8          20u
#define DW8_D3DFMT_A8R8G8B8        21u
#define DW8_D3DFMT_X8R8G8B8        22u
#define DW8_D3DFMT_R5G6B5          23u
#define DW8_D3DFMT_X1R5G5B5        24u
#define DW8_D3DFMT_A1R5G5B5        25u
#define DW8_D3DFMT_A4R4G4B4        26u
#define DW8_D3DFMT_R3G3B2          27u
#define DW8_D3DFMT_A8              28u
#define DW8_D3DFMT_A8R3G3B2        29u
#define DW8_D3DFMT_X4R4G4B4        30u
#define DW8_D3DFMT_A2B10G10R10     31u
#define DW8_D3DFMT_A8B8G8R8        32u
#define DW8_D3DFMT_X8B8G8R8        33u
#define DW8_D3DFMT_G16R16          34u
#define DW8_D3DFMT_A2R10G10B10     35u
#define DW8_D3DFMT_A16B16G16R16    36u
#define DW8_D3DFMT_A8P8            40u
#define DW8_D3DFMT_P8              41u
#define DW8_D3DFMT_L8              50u
#define DW8_D3DFMT_A8L8            51u
#define DW8_D3DFMT_A4L4            52u
#define DW8_D3DFMT_V8U8            60u
#define DW8_D3DFMT_L6V5U5          61u
#define DW8_D3DFMT_X8L8V8U8        62u
#define DW8_D3DFMT_Q8W8V8U8        63u
#define DW8_D3DFMT_V16U16          64u
#define DW8_D3DFMT_D16_LOCKABLE    70u
#define DW8_D3DFMT_D32             71u
#define DW8_D3DFMT_D15S1           73u
#define DW8_D3DFMT_D24S8           75u
#define DW8_D3DFMT_D24X8           77u
#define DW8_D3DFMT_D24X4S4         79u
#define DW8_D3DFMT_D16             80u
#define DW8_D3DFMT_L16             81u
#define DW8_D3DFMT_D32F_LOCKABLE   82u
#define DW8_D3DFMT_D24FS8          83u
#define DW8_D3DFMT_Q16W16V16U16    110u
#define DW8_D3DFMT_R16F            111u
#define DW8_D3DFMT_G16R16F         112u
#define DW8_D3DFMT_A16B16G16R16F   113u
#define DW8_D3DFMT_R32F            114u
#define DW8_D3DFMT_G32R32F         115u
#define DW8_D3DFMT_A32B32G32R32F   116u
#define DW8_D3DFMT_CxV8U8          117u

/* D3D9 FourCC codes (little-endian) */
#define DW8_D3DFMT_DXT1 DW8_D3DFMT_MAKEFOURCC('D', 'X', 'T', '1') /* 0x31545844 */
#define DW8_D3DFMT_DXT2 DW8_D3DFMT_MAKEFOURCC('D', 'X', 'T', '2') /* 0x32545844 */
#define DW8_D3DFMT_DXT3 DW8_D3DFMT_MAKEFOURCC('D', 'X', 'T', '3') /* 0x33545844 */
#define DW8_D3DFMT_DXT4 DW8_D3DFMT_MAKEFOURCC('D', 'X', 'T', '4') /* 0x34545844 */
#define DW8_D3DFMT_DXT5 DW8_D3DFMT_MAKEFOURCC('D', 'X', 'T', '5') /* 0x35545844 */
#define DW8_D3DFMT_ATI1 DW8_D3DFMT_MAKEFOURCC('A', 'T', 'I', '1') /* 0x31495441 */
#define DW8_D3DFMT_ATI2 DW8_D3DFMT_MAKEFOURCC('A', 'T', 'I', '2') /* 0x32495441 */
#define DW8_D3DFMT_INTZ DW8_D3DFMT_MAKEFOURCC('I', 'N', 'T', 'Z') /* 0x5A544E49 */
#define DW8_D3DFMT_DF16 DW8_D3DFMT_MAKEFOURCC('D', 'F', '1', '6') /* 0x36314644 */
#define DW8_D3DFMT_DF24 DW8_D3DFMT_MAKEFOURCC('D', 'F', '2', '4') /* 0x34324644 */
#define DW8_D3DFMT_RAWZ DW8_D3DFMT_MAKEFOURCC('R', 'A', 'W', 'Z') /* 0x5A574152 */
#define DW8_D3DFMT_NULL DW8_D3DFMT_MAKEFOURCC('N', 'U', 'L', 'L') /* 0x4C4C554E */

/* Exact VkFormat numeric constants from vulkan_core.h */
#define DW8_VK_FMT_UNDEFINED              0u
#define DW8_VK_FMT_R4G4_UNORM_PACK8       1u
#define DW8_VK_FMT_B4G4R4A4_UNORM_PACK16  3u
#define DW8_VK_FMT_R5G6B5_UNORM_PACK16    4u
#define DW8_VK_FMT_A1R5G5B5_UNORM_PACK16  8u
#define DW8_VK_FMT_R8_UNORM               9u
#define DW8_VK_FMT_R8G8_UNORM             16u
#define DW8_VK_FMT_R8G8_SNORM             17u
#define DW8_VK_FMT_B8G8R8_UNORM           30u
#define DW8_VK_FMT_R8G8B8A8_UNORM         37u
#define DW8_VK_FMT_R8G8B8A8_SNORM         38u
#define DW8_VK_FMT_B8G8R8A8_UNORM         44u
#define DW8_VK_FMT_A2R10G10B10_UNORM_PACK32 58u
#define DW8_VK_FMT_A2B10G10R10_UNORM_PACK32 64u
#define DW8_VK_FMT_R16_UNORM              70u
#define DW8_VK_FMT_R16_SFLOAT             76u
#define DW8_VK_FMT_R16G16_UNORM           77u
#define DW8_VK_FMT_R16G16_SNORM           78u
#define DW8_VK_FMT_R16G16_SFLOAT          83u
#define DW8_VK_FMT_R16G16B16A16_UNORM     91u
#define DW8_VK_FMT_R16G16B16A16_SNORM     92u
#define DW8_VK_FMT_R16G16B16A16_SFLOAT    97u
#define DW8_VK_FMT_R32_SFLOAT             100u
#define DW8_VK_FMT_R32G32_SFLOAT          103u
#define DW8_VK_FMT_R32G32B32A32_SFLOAT    109u
#define DW8_VK_FMT_D16_UNORM              124u
#define DW8_VK_FMT_X8_D24_UNORM_PACK32    125u
#define DW8_VK_FMT_D32_SFLOAT             126u
#define DW8_VK_FMT_D24_UNORM_S8_UINT      129u
#define DW8_VK_FMT_BC1_RGBA_UNORM_BLOCK   133u
#define DW8_VK_FMT_BC2_UNORM_BLOCK        135u
#define DW8_VK_FMT_BC3_UNORM_BLOCK        137u
#define DW8_VK_FMT_BC4_UNORM_BLOCK        139u
#define DW8_VK_FMT_BC5_UNORM_BLOCK        141u

typedef struct {
    uint32_t    d3d_fmt;
    const char *name;
    uint8_t     block_w;               /* 1 uncompressed, 4 for BC1-5 */
    uint8_t     block_h;               /* 1 uncompressed, 4 for BC1-5 */
    uint8_t     block_bytes;           /* Bytes per pixel (1x1) or per 4x4 BC block */
    uint8_t     is_bc;                 /* 1 for DXT1..5, ATI1, ATI2 */
    uint8_t     is_depth;              /* 1 for depth/stencil & depth-texture FourCCs */
    uint8_t     is_depth_sampled;      /* 1 for INTZ, DF16, DF24, RAWZ */
    uint8_t     needs_ati2_rg_swizzle; /* 1 for ATI2: VkComponentMapping{G,R,ONE,ONE} */
    uint8_t     _reserved;
    uint32_t    vk_fmt;                /* Exact VkFormat numeric value */
} dw8_d3d9_fmt_info_t;

/* Look up D3D9 format metadata; returns NULL if d3d_fmt is unknown. */
const dw8_d3d9_fmt_info_t *dw8_d3d9_fmt_lookup(uint32_t d3d_fmt);

/* Access the full read-only table for iteration/diagnostics. */
const dw8_d3d9_fmt_info_t *dw8_d3d9_fmt_table_data(size_t *out_count);

/*
 * Geometry helpers (overflow-safe).
 * For unknown formats, helpers fall back to 1x1 block with 4 bytes/pixel.
 * Passing w == 0 or h == 0 yields 0. In level_bytes, d == 0 is treated as 1 (2D).
 */
uint32_t dw8_d3d9_fmt_row_pitch(uint32_t d3d_fmt, uint32_t w);
uint64_t dw8_d3d9_fmt_slice_pitch(uint32_t d3d_fmt, uint32_t w, uint32_t h);
uint64_t dw8_d3d9_fmt_byte_offset(uint32_t d3d_fmt, uint32_t left, uint32_t top,
                                  uint32_t slice, uint32_t row_pitch,
                                  uint32_t slice_pitch);
uint64_t dw8_d3d9_fmt_level_bytes(uint32_t d3d_fmt, uint32_t w, uint32_t h,
                                  uint32_t d);

#ifdef __cplusplus
}
#endif

#endif /* DW8_D3D9_FMT_TABLE_H */
