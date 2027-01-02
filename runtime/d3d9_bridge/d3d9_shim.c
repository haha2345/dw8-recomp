/*
 * runtime/d3d9_bridge/d3d9_shim.c
 *
 * D3D9 (Direct3DCreate9 + IDirect3D9 / IDirect3DDevice9 / resource COM objects)
 * and d3dx9_43.dll (6 math functions wired to d3dx9_math.cpp + real CTAB parser).
 *
 * When compiled with -DDW8_ENABLE_DXVK_NATIVE, all D3D9 calls forward to the
 * real dxvk-native Vulkan backend (dxvk_backend.cpp / libdxvk_d3d9.so).
 * Without DW8_ENABLE_DXVK_NATIVE, runs in lightweight headless stub mode so
 * smoke_test and offline bring-up continue to work with zero Vulkan dependency.
 */
#define _POSIX_C_SOURCE 200809L
#include "d3d9_ctab.h"
#include "d3d9_fmt_table.h"
#include "d3d9_shim.h"
#include "ui_glyphs.h"
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(DW8_ENABLE_KTGL_HOOK) || defined(DW8_ENABLE_VK_ADRENO)
#include "../ktgl_hook/ktgl_hook.h"
#endif

/* Weak hook into runtime/video/dshow_shim.c so headless/no-FFmpeg builds still link cleanly */
extern void dw8_dshow_register_frame_upload_cb(int (*cb)(uint32_t d3d9_tex_va, const uint8_t *bgra,
                                                         uint32_t w, uint32_t h, uint32_t stride)) __attribute__((weak));

#ifdef DW8_ENABLE_DXVK_NATIVE
#include "../../host_pc/dxvk_oracle/dxvk_backend.h"
/* TU-local write-once mirror of dw8_dxvk_is_active() to avoid a cross-TU call + acquire fence per draw/state call */
static int g_dxvk_active = 0;
static inline int dw8_dxvk_active_fast(void) {
    return __builtin_expect(__atomic_load_n(&g_dxvk_active, __ATOMIC_RELAXED), 1);
}
static int d3d9_dxvk_upload_bgra_frame(uint32_t d3d9_tex_va, const uint8_t *bgra,
                                       uint32_t w, uint32_t h, uint32_t stride) {
    return (int)dw8_dxvk_tex_upload_bgra_bottom_up(d3d9_tex_va, bgra, w, h, stride);
}
#elif defined(DW8_ENABLE_VK_ADRENO)
#include "../vk_adreno/vk_adreno_backend.h"
extern int dw8_vk_set_stream_source_freq(uint32_t stream, uint32_t freq);
static int g_vk_adreno_active = 0;
static inline int dw8_vk_active_fast(void) {
    return __builtin_expect(__atomic_load_n(&g_vk_adreno_active, __ATOMIC_RELAXED), 1);
}
static uint32_t d3d9_sm3_dword_len(const uint32_t *p) {
    if (!p) return 0;
    uint32_t i = 1u;
    while (i < 16384u) {
        uint32_t tok = p[i];
        if (tok == 0x0000FFFFu) return i + 1u;
        if ((tok & 0x0000FFFFu) == 0x0000FFFEu) {
            uint32_t cdwords = (tok >> 16) & 0x7FFFu;
            i += 1u + cdwords;
        } else {
            i += 1u;
        }
    }
    return 1u;
}
static uint32_t g_active_d3d9_va        = 0u;
static uint32_t g_active_dev_va         = 0u;
static uint32_t g_active_focus_hwnd     = 0u;
static uint32_t g_active_behavior_flags = 0u;

static pthread_mutex_t g_vk_fmv_mtx         = PTHREAD_MUTEX_INITIALIZER;
static uint8_t        *g_vk_fmv_scratch     = NULL;
static size_t          g_vk_fmv_scratch_cap = 0u;

static inline int is_valid_guest_com_va_c(uint32_t va);

static int d3d9_vk_adreno_upload_bgra_frame(uint32_t d3d9_tex_va, const uint8_t *bgra,
                                             uint32_t w, uint32_t h, uint32_t stride) {
    if (!dw8_vk_active_fast() || !d3d9_tex_va || !bgra || w == 0u || h == 0u) {
        return -1;
    }
    uint32_t row_bytes  = w * 4u;
    uint32_t eff_stride = (stride >= row_bytes) ? stride : row_bytes;
    uint32_t copy_w     = w;
    uint32_t copy_h     = h;
    uint32_t host_id    = d3d9_tex_va;
    if (is_valid_guest_com_va_c(d3d9_tex_va)) {
        uint32_t tw = rd32(d3d9_tex_va + 0x0Cu);
        uint32_t th = rd32(d3d9_tex_va + 0x10u);
        if (tw > 0u && th > 0u) {
            if (copy_w > tw) copy_w = tw;
            if (copy_h > th) copy_h = th;
        }
    }
    uint32_t dst_pitch  = copy_w * 4u;
    size_t   need_bytes = (size_t)dst_pitch * (size_t)copy_h;
    if (need_bytes == 0u) return -1;

    pthread_mutex_lock(&g_vk_fmv_mtx);
    if (g_vk_fmv_scratch_cap < need_bytes) {
        uint8_t *nb = (uint8_t *)realloc(g_vk_fmv_scratch, need_bytes);
        if (!nb) {
            pthread_mutex_unlock(&g_vk_fmv_mtx);
            return -1;
        }
        g_vk_fmv_scratch     = nb;
        g_vk_fmv_scratch_cap = need_bytes;
    }
    /* Flip bottom-up D3D9/DirectShow orientation matching dxvk_backend.cpp */
    for (uint32_t y = 0u; y < copy_h; ++y) {
        const uint8_t *src_row = bgra + (size_t)y * (size_t)eff_stride;
        uint8_t *dst_row = g_vk_fmv_scratch + (size_t)(copy_h - 1u - y) * (size_t)dst_pitch;
        memcpy(dst_row, src_row, dst_pitch);
    }
    int rc = dw8_vk_upload_texture_level(host_id, 0u, g_vk_fmv_scratch,
                                         dst_pitch, copy_w, copy_h, 21u /* D3DFMT_A8R8G8B8 */);
    pthread_mutex_unlock(&g_vk_fmv_mtx);
    return rc;
}
#endif

/* ============================================================================
 * Device shader constant register files (SM 3.0: VS 256c/16i/16b, PS 224c/16i/16b)
 * ============================================================================ */
static float    g_vs_const_f[256][4];
static float    g_ps_const_f[224][4];
static int32_t  g_vs_const_i[16][4];
static int32_t  g_ps_const_i[16][4];
static uint32_t g_vs_const_b[16];
static uint32_t g_ps_const_b[16];

static inline int d3d9_sc_is_sb_recording(void);

static void d3d9_reset_shader_const_cache(void) {
    memset(g_vs_const_f, 0, sizeof(g_vs_const_f));
    memset(g_ps_const_f, 0, sizeof(g_ps_const_f));
    memset(g_vs_const_i, 0, sizeof(g_vs_const_i));
    memset(g_ps_const_i, 0, sizeof(g_ps_const_i));
    memset(g_vs_const_b, 0, sizeof(g_vs_const_b));
    memset(g_ps_const_b, 0, sizeof(g_ps_const_b));
}

void dw8_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count);
void dw8_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count);
void dw8_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count);

void dw8_d3d9_get_shader_const_f(int is_ps, uint32_t start_reg, float *out, uint32_t vec4_count) {
    if (!out || vec4_count == 0) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
    const float (*src)[4] = is_ps ? g_ps_const_f : g_vs_const_f;
    memcpy(out, src[start_reg], (size_t)vec4_count * 16u);
}

void dw8_d3d9_get_shader_const_i(int is_ps, uint32_t start_reg, int32_t *out, uint32_t vec4_count) {
    if (!out || vec4_count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
    const int32_t (*src)[4] = is_ps ? g_ps_const_i : g_vs_const_i;
    memcpy(out, src[start_reg], (size_t)vec4_count * 16u);
}

void dw8_d3d9_get_shader_const_b(int is_ps, uint32_t start_reg, uint32_t *out, uint32_t count) {
    if (!out || count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
    const uint32_t *src = is_ps ? g_ps_const_b : g_vs_const_b;
    memcpy(out, &src[start_reg], (size_t)count * 4u);
}

static uint32_t g_d3d9_max_frames = 0;
static uint32_t g_d3d9_frames     = 0;
static uint32_t g_stat_tex        = 0;
static uint32_t g_stat_vb         = 0;
static uint32_t g_stat_ib         = 0;
static uint32_t g_stat_rt         = 0;
static uint32_t g_stat_vs         = 0;
static uint32_t g_stat_ps         = 0;
static uint32_t g_stat_vdecl      = 0;
static uint32_t g_stat_draws      = 0;
static uint32_t g_draws_this_frame = 0;
static uint32_t g_last_frame_draws = 0;
static uint32_t g_peak_frame_draws = 0;
static uint32_t g_peak_frame_num   = 0;
static uint64_t g_stat_state_calls = 0;
static uint64_t g_stat_state_hits  = 0;

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
extern void dw8_faudio_det_pump_frame(uint32_t samples) __attribute__((weak));
extern int  dw8_probe_current_state(uint32_t *out_draws) __attribute__((weak));

#define DW8_D3D9_DET_SHADER_MAP_CAP 4096u
typedef struct {
    uint32_t shader_va;
    uint64_t bc_hash64;
} dw8_d3d9_det_shader_slot_t;

static dw8_d3d9_det_shader_slot_t g_d3d9_det_shaders[DW8_D3D9_DET_SHADER_MAP_CAP];

static uint32_t d3d9_det_sm3_dword_len(const uint32_t *p) {
    if (!p) return 0u;
    uint32_t i = 1u;
    while (i < 16384u) {
        uint32_t tok = p[i];
        if (tok == 0x0000FFFFu) return i + 1u;
        if ((tok & 0x0000FFFFu) == 0x0000FFFEu) {
            uint32_t cdwords = (tok >> 16) & 0x7FFFu;
            i += 1u + cdwords;
        } else {
            i += 1u;
        }
    }
    return 1u;
}

static void d3d9_det_register_shader_bc(uint32_t shader_va, uint32_t func_va) {
    if (!shader_va || !(dw8_det_is_enabled && dw8_det_is_enabled())) return;
    uint64_t h = (uint64_t)shader_va;
    if (func_va && g_dw8_mem_base && dw8_mem_is_committed(func_va, 8u) && dw8_det_fnv1a64_update) {
        const uint32_t *bc = (const uint32_t *)DW8_PTR(func_va);
        uint32_t dwords = d3d9_det_sm3_dword_len(bc);
        if (dwords > 0u && dw8_mem_is_committed(func_va, dwords * 4u)) {
            h = dw8_det_fnv1a64_update(DW8_DET_FNV1A64_OFFSET_BASIS, bc, (size_t)dwords * 4u);
        }
    }
    uint32_t idx = ((shader_va >> 4) * 2654435761u) & (DW8_D3D9_DET_SHADER_MAP_CAP - 1u);
    for (uint32_t step = 0u; step < DW8_D3D9_DET_SHADER_MAP_CAP; ++step) {
        uint32_t pos = (idx + step) & (DW8_D3D9_DET_SHADER_MAP_CAP - 1u);
        if (g_d3d9_det_shaders[pos].shader_va == 0u ||
            g_d3d9_det_shaders[pos].shader_va == shader_va) {
            g_d3d9_det_shaders[pos].shader_va = shader_va;
            g_d3d9_det_shaders[pos].bc_hash64 = h;
            return;
        }
    }
}

static uint64_t d3d9_det_lookup_shader_tok(uint32_t shader_va) {
    if (shader_va == 0u) return 0ULL;
    uint32_t idx = ((shader_va >> 4) * 2654435761u) & (DW8_D3D9_DET_SHADER_MAP_CAP - 1u);
    for (uint32_t step = 0u; step < DW8_D3D9_DET_SHADER_MAP_CAP; ++step) {
        uint32_t pos = (idx + step) & (DW8_D3D9_DET_SHADER_MAP_CAP - 1u);
        if (g_d3d9_det_shaders[pos].shader_va == shader_va) {
            return g_d3d9_det_shaders[pos].bc_hash64;
        }
        if (g_d3d9_det_shaders[pos].shader_va == 0u) {
            break;
        }
    }
    return (uint64_t)shader_va;
}
#endif

static float    g_stub_clip_planes[8][4];
static uint16_t g_stub_gamma_ramp[3][256];

static void d3d9_reset_stub_gamma_ramp(void) {
    for (uint32_t ch = 0; ch < 3u; ++ch) {
        for (uint32_t i = 0; i < 256u; ++i) {
            g_stub_gamma_ramp[ch][i] = (uint16_t)(i * 257u);
        }
    }
}

/* ============================================================================
 * Lightweight per-device D3D9 redundant state filter (~3.9 KiB, fits in L1D).
 * Soundness invariants:
 *   1. Completely bypassed (no hit, no update) during BeginStateBlock..EndStateBlock.
 *   2. Fully invalidated on CreateDevice, Reset, StateBlock::Apply, or device change.
 *   3. Cross-invalidates VertexDeclaration <-> FVF per D3D9 specification.
 *   4. Invalidates StreamSource[0] on DrawPrimitiveUP and StreamSource[0]+Indices on
 *      DrawIndexedPrimitiveUP per D3D9 specification.
 *   5. Scrubs any destroyed guest_va on COM Release(rc==0) under g_sc_mtx + epoch
 *      so cross-thread resource destruction never races with main-thread RMW.
 * ============================================================================ */
#define DW8_SC_MAX_SAMPLERS 21u /* 0..15 PS + 16 DMAP(256) + 17..20 VTX(257..260) */

typedef struct {
    uint64_t epoch;
    uint32_t dev_va;
    int      in_sb_recording;

    uint64_t rs_valid[4];
    uint32_t rs_val[256];

    uint16_t ss_valid[DW8_SC_MAX_SAMPLERS];
    uint32_t ss_val[DW8_SC_MAX_SAMPLERS][16];

    uint64_t tss_valid[8];
    uint32_t tss_val[8][36];

    uint32_t tex_valid;
    uint32_t tex_va[DW8_SC_MAX_SAMPLERS];

    uint16_t stream_valid;
    uint32_t stream_vb[16];
    uint32_t stream_off[16];
    uint32_t stream_stride[16];

    uint16_t stream_freq_valid;
    uint32_t stream_freq[16];

    uint8_t  vs_valid;
    uint8_t  ps_valid;
    uint8_t  vdecl_valid;
    uint8_t  fvf_valid;
    uint8_t  ib_valid;
    uint32_t vs_va;
    uint32_t ps_va;
    uint32_t vdecl_va;
    uint32_t fvf_val;
    uint32_t ib_va;
} dw8_d3d9_state_cache_t;

static pthread_mutex_t        g_sc_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_d3d9_state_cache_t g_sc;

static inline int d3d9_sc_is_sb_recording(void) {
    return __atomic_load_n(&g_sc.in_sb_recording, __ATOMIC_ACQUIRE) != 0;
}

static inline void d3d9_sc_invalidate_all_locked(uint32_t dev_va) {
    int rec = g_sc.in_sb_recording;
    uint64_t next_epoch = g_sc.epoch + 1ull;
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.dev_va = dev_va;
    g_sc.in_sb_recording = rec;
    g_sc.epoch = next_epoch ? next_epoch : 1ull;
}

static void d3d9_sc_invalidate_all(uint32_t dev_va) {
    pthread_mutex_lock(&g_sc_mtx);
    d3d9_sc_invalidate_all_locked(dev_va);
    pthread_mutex_unlock(&g_sc_mtx);
}

static void d3d9_sc_invalidate_keep_dev(void) {
    pthread_mutex_lock(&g_sc_mtx);
    d3d9_sc_invalidate_all_locked(g_sc.dev_va);
    pthread_mutex_unlock(&g_sc_mtx);
}

static void d3d9_sc_set_sb_recording(int rec) {
    pthread_mutex_lock(&g_sc_mtx);
    __atomic_store_n(&g_sc.in_sb_recording, rec, __ATOMIC_RELEASE);
    g_sc.epoch++;
    pthread_mutex_unlock(&g_sc_mtx);
}

static inline int d3d9_sc_map_sampler(uint32_t stage) {
    if (__builtin_expect(stage < 16u, 1)) return (int)stage;
    if (stage >= 256u && stage <= 260u) return (int)(16u + (stage - 256u));
    return -1;
}

static inline uint32_t d3d9_sc_unmap_sampler(uint32_t slot) {
    if (slot < 16u) return slot;
    if (slot < DW8_SC_MAX_SAMPLERS) return 256u + (slot - 16u);
    return 0u;
}

#if !defined(DW8_ENABLE_DXVK_NATIVE)
typedef struct {
    uint64_t rs_valid[4];
    uint32_t rs_val[256];
    uint16_t ss_valid[DW8_SC_MAX_SAMPLERS];
    uint32_t ss_val[DW8_SC_MAX_SAMPLERS][16];
    uint64_t tss_valid[8];
    uint32_t tss_val[8][36];
    uint32_t tex_valid;
    uint32_t tex_va[DW8_SC_MAX_SAMPLERS];
    uint16_t stream_valid;
    uint32_t stream_vb[16];
    uint32_t stream_off[16];
    uint32_t stream_stride[16];
    uint16_t stream_freq_valid;
    uint32_t stream_freq[16];
    uint8_t  vp_valid, scissor_valid, clip_valid;
    uint8_t  vs_valid, ps_valid, vdecl_valid, fvf_valid, ib_valid;
    uint32_t vp_x, vp_y, vp_w, vp_h;
    float    vp_minz, vp_maxz;
    int32_t  scissor_rect[4];
    float    clip_planes[8][4];
    uint32_t vs_va, ps_va, vdecl_va, fvf_val, ib_va;
    uint64_t vs_cf_valid[4];
    float    vs_cf[256][4];
    uint64_t ps_cf_valid[4];
    float    ps_cf[224][4];
    uint16_t vs_ci_valid;
    int32_t  vs_ci[16][4];
    uint16_t ps_ci_valid;
    int32_t  ps_ci[16][4];
    uint16_t vs_cb_valid;
    uint32_t vs_cb[16];
    uint16_t ps_cb_valid;
    uint32_t ps_cb[16];
} dw8_vk_sb_t;

static dw8_vk_sb_t     g_vk_live;
static dw8_vk_sb_t     g_vk_sb_rec;
static pthread_mutex_t g_vk_sb_mtx      = PTHREAD_MUTEX_INITIALIZER;
static dw8_vk_sb_t   **g_vk_sbs         = NULL;
static uint32_t        g_vk_sb_cap      = 0u;
static uint32_t        g_vk_sb_cnt      = 0u;
static uint32_t       *g_vk_sb_free     = NULL;
static uint32_t        g_vk_sb_free_cap = 0u;
static uint32_t        g_vk_sb_free_cnt = 0u;

static void vk_sb_seed_defaults(dw8_vk_sb_t *sb, uint32_t w, uint32_t h) {
    memset(sb, 0, sizeof(*sb));
    for (uint32_t i = 0; i < 4u; ++i) sb->rs_valid[i] = ~0ull;
    sb->rs_val[7]   = 1u;          /* ZENABLE */
    sb->rs_val[8]   = 3u;          /* FILLMODE = SOLID */
    sb->rs_val[9]   = 2u;          /* SHADEMODE = GOURAUD */
    sb->rs_val[14]  = 1u;          /* ZWRITEENABLE */
    sb->rs_val[15]  = 0u;          /* ALPHATESTENABLE */
    sb->rs_val[19]  = 2u;          /* SRCBLEND = ONE */
    sb->rs_val[20]  = 1u;          /* DESTBLEND = ZERO */
    sb->rs_val[22]  = 3u;          /* CULLMODE = CCW */
    sb->rs_val[23]  = 4u;          /* ZFUNC = LESSEQUAL */
    sb->rs_val[24]  = 0u;          /* ALPHAREF */
    sb->rs_val[25]  = 8u;          /* ALPHAFUNC = ALWAYS */
    sb->rs_val[27]  = 0u;          /* ALPHABLENDENABLE */
    sb->rs_val[52]  = 0u;          /* STENCILENABLE */
    sb->rs_val[53]  = 1u;          /* STENCILFAIL = KEEP */
    sb->rs_val[54]  = 1u;          /* STENCILZFAIL = KEEP */
    sb->rs_val[55]  = 1u;          /* STENCILPASS = KEEP */
    sb->rs_val[56]  = 8u;          /* STENCILFUNC = ALWAYS */
    sb->rs_val[57]  = 0u;          /* STENCILREF */
    sb->rs_val[58]  = 0xFFFFFFFFu; /* STENCILMASK */
    sb->rs_val[59]  = 0xFFFFFFFFu; /* STENCILWRITEMASK */
    sb->rs_val[60]  = 0xFFFFFFFFu; /* TEXTUREFACTOR */
    sb->rs_val[168] = 0xFu;        /* COLORWRITEENABLE */
    sb->rs_val[171] = 1u;          /* BLENDOP = ADD */
    sb->rs_val[174] = 0u;          /* SCISSORTESTENABLE */
    sb->rs_val[185] = 0u;          /* TWOSIDEDSTENCILMODE */
    sb->rs_val[186] = 1u;          /* CCW_STENCILFAIL = KEEP */
    sb->rs_val[187] = 1u;          /* CCW_STENCILZFAIL = KEEP */
    sb->rs_val[188] = 1u;          /* CCW_STENCILPASS = KEEP */
    sb->rs_val[189] = 8u;          /* CCW_STENCILFUNC = ALWAYS */
    sb->rs_val[190] = 0xFu;        /* COLORWRITEENABLE1 */
    sb->rs_val[191] = 0xFu;        /* COLORWRITEENABLE2 */
    sb->rs_val[192] = 0xFu;        /* COLORWRITEENABLE3 */
    sb->rs_val[193] = 0xFFFFFFFFu; /* BLENDFACTOR */
    sb->rs_val[194] = 0u;          /* SRGBWRITEENABLE */
    sb->rs_val[206] = 0u;          /* SEPARATEALPHABLENDENABLE */
    sb->rs_val[207] = 2u;          /* SRCBLENDALPHA = ONE */
    sb->rs_val[208] = 1u;          /* DESTBLENDALPHA = ZERO */
    sb->rs_val[209] = 1u;          /* BLENDOPALPHA = ADD */

    for (uint32_t s = 0; s < DW8_SC_MAX_SAMPLERS; ++s) {
        sb->ss_valid[s]   = 0xFFFFu;
        sb->ss_val[s][1]  = 1u; /* ADDRESSU = WRAP */
        sb->ss_val[s][2]  = 1u; /* ADDRESSV = WRAP */
        sb->ss_val[s][3]  = 1u; /* ADDRESSW = WRAP */
        sb->ss_val[s][5]  = 1u; /* MAGFILTER = POINT */
        sb->ss_val[s][6]  = 1u; /* MINFILTER = POINT */
        sb->ss_val[s][7]  = 0u; /* MIPFILTER = NONE */
        sb->ss_val[s][10] = 1u; /* MAXANISOTROPY = 1 */
    }
    for (uint32_t st = 0; st < 8u; ++st) {
        sb->tss_valid[st] = (1ull << 36) - 1ull;
        if (st == 0u) {
            sb->tss_val[0][1] = 4u; /* MODULATE */
            sb->tss_val[0][2] = 2u; /* TEXTURE */
            sb->tss_val[0][3] = 0u; /* DIFFUSE */
            sb->tss_val[0][4] = 2u; /* SELECTARG1 */
            sb->tss_val[0][5] = 2u; /* TEXTURE */
            sb->tss_val[0][6] = 0u; /* DIFFUSE */
        } else {
            sb->tss_val[st][1] = 1u; /* DISABLE */
            sb->tss_val[st][4] = 1u; /* DISABLE */
        }
    }
    sb->tex_valid = (1u << DW8_SC_MAX_SAMPLERS) - 1u;
    sb->stream_valid = 0xFFFFu;
    sb->stream_freq_valid = 0xFFFFu;
    for (uint32_t st = 0; st < 16u; ++st) sb->stream_freq[st] = 1u;
    sb->vp_valid = 1u;
    sb->vp_x = 0u; sb->vp_y = 0u; sb->vp_w = w; sb->vp_h = h;
    sb->vp_minz = 0.0f; sb->vp_maxz = 1.0f;
    sb->scissor_valid = 1u;
    sb->scissor_rect[0] = 0; sb->scissor_rect[1] = 0;
    sb->scissor_rect[2] = (int32_t)w; sb->scissor_rect[3] = (int32_t)h;
    sb->clip_valid = 0xFFu;
    sb->vs_valid = 1u;
    sb->ps_valid = 1u;
    sb->vdecl_valid = 1u;
    sb->fvf_valid = 0u;
    sb->ib_valid = 1u;
    for (uint32_t i = 0; i < 4u; ++i) sb->vs_cf_valid[i] = ~0ull;
    sb->ps_cf_valid[0] = ~0ull;
    sb->ps_cf_valid[1] = ~0ull;
    sb->ps_cf_valid[2] = ~0ull;
    sb->ps_cf_valid[3] = (1ull << 32) - 1ull;
    sb->vs_ci_valid = 0xFFFFu;
    sb->ps_ci_valid = 0xFFFFu;
    sb->vs_cb_valid = 0xFFFFu;
    sb->ps_cb_valid = 0xFFFFu;
}

static uint32_t vk_sb_alloc_slot(const dw8_vk_sb_t *src) {
    uint32_t idx = UINT32_MAX;
    pthread_mutex_lock(&g_vk_sb_mtx);
    if (g_vk_sb_free_cnt > 0u) {
        idx = g_vk_sb_free[--g_vk_sb_free_cnt];
    } else {
        if (g_vk_sb_cnt >= g_vk_sb_cap) {
            uint32_t ncap = g_vk_sb_cap ? (g_vk_sb_cap * 2u) : 256u;
            dw8_vk_sb_t **narr = (dw8_vk_sb_t **)realloc(g_vk_sbs, (size_t)ncap * sizeof(dw8_vk_sb_t *));
            if (!narr) {
                pthread_mutex_unlock(&g_vk_sb_mtx);
                return 0u;
            }
            memset(narr + g_vk_sb_cap, 0, (size_t)(ncap - g_vk_sb_cap) * sizeof(dw8_vk_sb_t *));
            g_vk_sbs = narr;
            g_vk_sb_cap = ncap;
        }
        dw8_vk_sb_t *blk = (dw8_vk_sb_t *)calloc(1u, sizeof(dw8_vk_sb_t));
        if (!blk) {
            pthread_mutex_unlock(&g_vk_sb_mtx);
            return 0u;
        }
        idx = g_vk_sb_cnt++;
        g_vk_sbs[idx] = blk;
    }
    if (idx < g_vk_sb_cnt && g_vk_sbs[idx]) {
        if (src) *g_vk_sbs[idx] = *src;
        else memset(g_vk_sbs[idx], 0, sizeof(dw8_vk_sb_t));
    }
    pthread_mutex_unlock(&g_vk_sb_mtx);
    return (idx != UINT32_MAX) ? (idx + 1u) : 0u;
}

static dw8_vk_sb_t *vk_sb_get_slot(uint32_t slot_id) {
    if (slot_id == 0u || slot_id == 0xFFFFFFFFu) return NULL;
    dw8_vk_sb_t *res = NULL;
    pthread_mutex_lock(&g_vk_sb_mtx);
    uint32_t idx = slot_id - 1u;
    if (idx < g_vk_sb_cnt) res = g_vk_sbs[idx];
    pthread_mutex_unlock(&g_vk_sb_mtx);
    return res;
}

static void vk_sb_release_slot(uint32_t slot_id) {
    if (slot_id == 0u || slot_id == 0xFFFFFFFFu) return;
    pthread_mutex_lock(&g_vk_sb_mtx);
    uint32_t idx = slot_id - 1u;
    if (idx < g_vk_sb_cnt && g_vk_sbs[idx]) {
        if (g_vk_sb_free_cnt >= g_vk_sb_free_cap) {
            uint32_t ncap = g_vk_sb_free_cap ? (g_vk_sb_free_cap * 2u) : 256u;
            uint32_t *nf = (uint32_t *)realloc(g_vk_sb_free, (size_t)ncap * sizeof(uint32_t));
            if (nf) {
                g_vk_sb_free = nf;
                g_vk_sb_free_cap = ncap;
            }
        }
        if (g_vk_sb_free_cnt < g_vk_sb_free_cap) {
            g_vk_sb_free[g_vk_sb_free_cnt++] = idx;
        }
    }
    pthread_mutex_unlock(&g_vk_sb_mtx);
}

static void vk_sb_shutdown_all(void) {
    pthread_mutex_lock(&g_vk_sb_mtx);
    for (uint32_t i = 0u; i < g_vk_sb_cnt; ++i) {
        free(g_vk_sbs[i]);
    }
    free(g_vk_sbs);
    g_vk_sbs = NULL;
    g_vk_sb_cap = 0u;
    g_vk_sb_cnt = 0u;
    free(g_vk_sb_free);
    g_vk_sb_free = NULL;
    g_vk_sb_free_cap = 0u;
    g_vk_sb_free_cnt = 0u;
    memset(&g_vk_live, 0, sizeof(g_vk_live));
    memset(&g_vk_sb_rec, 0, sizeof(g_vk_sb_rec));
    pthread_mutex_unlock(&g_vk_sb_mtx);
}

static void vk_sb_capture_from_live(dw8_vk_sb_t *dst) {
    if (!dst) return;
    for (uint32_t s = 0; s < 256u; ++s) {
        if (((dst->rs_valid[s >> 6] >> (s & 63u)) & 1ull) &&
            ((g_vk_live.rs_valid[s >> 6] >> (s & 63u)) & 1ull)) {
            dst->rs_val[s] = g_vk_live.rs_val[s];
        }
    }
    for (uint32_t samp = 0; samp < DW8_SC_MAX_SAMPLERS; ++samp) {
        for (uint32_t t = 0; t < 16u; ++t) {
            if (((dst->ss_valid[samp] >> t) & 1u) && ((g_vk_live.ss_valid[samp] >> t) & 1u)) {
                dst->ss_val[samp][t] = g_vk_live.ss_val[samp][t];
            }
        }
        if (((dst->tex_valid >> samp) & 1u) && ((g_vk_live.tex_valid >> samp) & 1u)) {
            dst->tex_va[samp] = g_vk_live.tex_va[samp];
        }
    }
    for (uint32_t st = 0; st < 8u; ++st) {
        for (uint32_t t = 0; t < 36u; ++t) {
            if (((dst->tss_valid[st] >> t) & 1ull) && ((g_vk_live.tss_valid[st] >> t) & 1ull)) {
                dst->tss_val[st][t] = g_vk_live.tss_val[st][t];
            }
        }
    }
    for (uint32_t st = 0; st < 16u; ++st) {
        if (((dst->stream_valid >> st) & 1u) && ((g_vk_live.stream_valid >> st) & 1u)) {
            dst->stream_vb[st]     = g_vk_live.stream_vb[st];
            dst->stream_off[st]    = g_vk_live.stream_off[st];
            dst->stream_stride[st] = g_vk_live.stream_stride[st];
        }
        if (((dst->stream_freq_valid >> st) & 1u) && ((g_vk_live.stream_freq_valid >> st) & 1u)) {
            dst->stream_freq[st] = g_vk_live.stream_freq[st];
        }
    }
    if (dst->vp_valid && g_vk_live.vp_valid) {
        dst->vp_x = g_vk_live.vp_x; dst->vp_y = g_vk_live.vp_y;
        dst->vp_w = g_vk_live.vp_w; dst->vp_h = g_vk_live.vp_h;
        dst->vp_minz = g_vk_live.vp_minz; dst->vp_maxz = g_vk_live.vp_maxz;
    }
    if (dst->scissor_valid && g_vk_live.scissor_valid) {
        memcpy(dst->scissor_rect, g_vk_live.scissor_rect, sizeof(dst->scissor_rect));
    }
    for (uint32_t cp = 0; cp < 8u; ++cp) {
        if (((dst->clip_valid >> cp) & 1u) && ((g_vk_live.clip_valid >> cp) & 1u)) {
            memcpy(dst->clip_planes[cp], g_vk_live.clip_planes[cp], 16u);
        }
    }
    if (dst->vs_valid && g_vk_live.vs_valid) dst->vs_va = g_vk_live.vs_va;
    if (dst->ps_valid && g_vk_live.ps_valid) dst->ps_va = g_vk_live.ps_va;
    if ((dst->vdecl_valid || dst->fvf_valid) && (g_vk_live.vdecl_valid || g_vk_live.fvf_valid)) {
        dst->vdecl_valid = g_vk_live.vdecl_valid;
        dst->vdecl_va    = g_vk_live.vdecl_va;
        dst->fvf_valid   = g_vk_live.fvf_valid;
        dst->fvf_val     = g_vk_live.fvf_val;
    }
    if (dst->ib_valid && g_vk_live.ib_valid) dst->ib_va = g_vk_live.ib_va;

    for (uint32_t r = 0; r < 256u; ++r) {
        if (((dst->vs_cf_valid[r >> 6] >> (r & 63u)) & 1ull) &&
            ((g_vk_live.vs_cf_valid[r >> 6] >> (r & 63u)) & 1ull)) {
            memcpy(dst->vs_cf[r], g_vk_live.vs_cf[r], 16u);
        }
    }
    for (uint32_t r = 0; r < 224u; ++r) {
        if (((dst->ps_cf_valid[r >> 6] >> (r & 63u)) & 1ull) &&
            ((g_vk_live.ps_cf_valid[r >> 6] >> (r & 63u)) & 1ull)) {
            memcpy(dst->ps_cf[r], g_vk_live.ps_cf[r], 16u);
        }
    }
    for (uint32_t r = 0; r < 16u; ++r) {
        if (((dst->vs_ci_valid >> r) & 1u) && ((g_vk_live.vs_ci_valid >> r) & 1u)) {
            memcpy(dst->vs_ci[r], g_vk_live.vs_ci[r], 16u);
        }
        if (((dst->ps_ci_valid >> r) & 1u) && ((g_vk_live.ps_ci_valid >> r) & 1u)) {
            memcpy(dst->ps_ci[r], g_vk_live.ps_ci[r], 16u);
        }
        if (((dst->vs_cb_valid >> r) & 1u) && ((g_vk_live.vs_cb_valid >> r) & 1u)) {
            dst->vs_cb[r] = g_vk_live.vs_cb[r];
        }
        if (((dst->ps_cb_valid >> r) & 1u) && ((g_vk_live.ps_cb_valid >> r) & 1u)) {
            dst->ps_cb[r] = g_vk_live.ps_cb[r];
        }
    }
}

static void vk_sb_apply_to_backend(const dw8_vk_sb_t *sb) {
    if (!sb) return;
#ifdef DW8_ENABLE_VK_ADRENO
    const int vk_on = dw8_vk_active_fast();
#endif
    for (uint32_t s = 0; s < 256u; ++s) {
        if ((sb->rs_valid[s >> 6] >> (s & 63u)) & 1ull) {
            uint32_t val = sb->rs_val[s];
            g_vk_live.rs_valid[s >> 6] |= (1ull << (s & 63u));
            g_vk_live.rs_val[s] = val;
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) {
                dw8_vk_set_render_state(s, val);
                if (s == 174u) dw8_vk_set_scissor_enable(val ? 1 : 0);
            }
#endif
        }
    }
    for (uint32_t samp = 0; samp < DW8_SC_MAX_SAMPLERS; ++samp) {
        uint32_t d3d_stage = d3d9_sc_unmap_sampler(samp);
        for (uint32_t t = 0; t < 16u; ++t) {
            if ((sb->ss_valid[samp] >> t) & 1u) {
                uint32_t val = sb->ss_val[samp][t];
                g_vk_live.ss_valid[samp] |= (uint16_t)(1u << t);
                g_vk_live.ss_val[samp][t] = val;
#ifdef DW8_ENABLE_VK_ADRENO
                if (vk_on) dw8_vk_set_sampler_state(d3d_stage, t, val);
#else
                (void)d3d_stage;
#endif
            }
        }
    }
    for (uint32_t st = 0; st < 8u; ++st) {
        for (uint32_t t = 0; t < 36u; ++t) {
            if ((sb->tss_valid[st] >> t) & 1ull) {
                uint32_t val = sb->tss_val[st][t];
                g_vk_live.tss_valid[st] |= (1ull << t);
                g_vk_live.tss_val[st][t] = val;
#ifdef DW8_ENABLE_VK_ADRENO
                if (vk_on) dw8_vk_set_texture_stage_state(st, t, val);
#endif
            }
        }
    }
    for (uint32_t samp = 0; samp < DW8_SC_MAX_SAMPLERS; ++samp) {
        if ((sb->tex_valid >> samp) & 1u) {
            uint32_t tex = sb->tex_va[samp];
            g_vk_live.tex_valid |= (1u << samp);
            g_vk_live.tex_va[samp] = tex;
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_texture(d3d9_sc_unmap_sampler(samp), tex);
#endif
        }
    }
    for (uint32_t st = 0; st < 16u; ++st) {
        if ((sb->stream_valid >> st) & 1u) {
            g_vk_live.stream_valid |= (uint16_t)(1u << st);
            g_vk_live.stream_vb[st]     = sb->stream_vb[st];
            g_vk_live.stream_off[st]    = sb->stream_off[st];
            g_vk_live.stream_stride[st] = sb->stream_stride[st];
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_stream_source(st, sb->stream_vb[st], sb->stream_off[st], sb->stream_stride[st]);
#endif
        }
        if ((sb->stream_freq_valid >> st) & 1u) {
            g_vk_live.stream_freq_valid |= (uint16_t)(1u << st);
            g_vk_live.stream_freq[st] = sb->stream_freq[st];
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_stream_source_freq(st, sb->stream_freq[st]);
#endif
        }
    }
    if (sb->vp_valid) {
        g_vk_live.vp_valid = 1u;
        g_vk_live.vp_x = sb->vp_x; g_vk_live.vp_y = sb->vp_y;
        g_vk_live.vp_w = sb->vp_w; g_vk_live.vp_h = sb->vp_h;
        g_vk_live.vp_minz = sb->vp_minz; g_vk_live.vp_maxz = sb->vp_maxz;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) dw8_vk_set_viewport(sb->vp_x, sb->vp_y, sb->vp_w, sb->vp_h, sb->vp_minz, sb->vp_maxz);
#endif
    }
    if (sb->scissor_valid) {
        g_vk_live.scissor_valid = 1u;
        memcpy(g_vk_live.scissor_rect, sb->scissor_rect, sizeof(g_vk_live.scissor_rect));
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) {
            dw8_vk_set_scissor(-1, sb->scissor_rect[0], sb->scissor_rect[1],
                               sb->scissor_rect[2], sb->scissor_rect[3]);
        }
#endif
    }
    for (uint32_t cp = 0; cp < 8u; ++cp) {
        if ((sb->clip_valid >> cp) & 1u) {
            g_vk_live.clip_valid |= (uint8_t)(1u << cp);
            memcpy(g_vk_live.clip_planes[cp], sb->clip_planes[cp], 16u);
            memcpy(g_stub_clip_planes[cp], sb->clip_planes[cp], 16u);
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on && cp < 6u) dw8_vk_set_clip_plane(cp, sb->clip_planes[cp]);
#endif
        }
    }
    if (sb->vs_valid) {
        g_vk_live.vs_valid = 1u; g_vk_live.vs_va = sb->vs_va;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) dw8_vk_set_shader(sb->vs_va, 0);
#endif
    }
    if (sb->ps_valid) {
        g_vk_live.ps_valid = 1u; g_vk_live.ps_va = sb->ps_va;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) dw8_vk_set_shader(sb->ps_va, 1);
#endif
    }
    if (sb->vdecl_valid) {
        g_vk_live.vdecl_valid = 1u; g_vk_live.vdecl_va = sb->vdecl_va; g_vk_live.fvf_valid = 0u;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) {
            if (sb->vdecl_va == 0u) dw8_vk_set_fvf(0u);
            dw8_vk_set_vertex_decl(sb->vdecl_va);
        }
#endif
    } else if (sb->fvf_valid) {
        g_vk_live.fvf_valid = 1u; g_vk_live.fvf_val = sb->fvf_val; g_vk_live.vdecl_valid = 0u;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) {
            if (sb->fvf_val == 0u) dw8_vk_set_vertex_decl(0u);
            dw8_vk_set_fvf(sb->fvf_val);
        }
#endif
    }
    if (sb->ib_valid) {
        g_vk_live.ib_valid = 1u; g_vk_live.ib_va = sb->ib_va;
#ifdef DW8_ENABLE_VK_ADRENO
        if (vk_on) dw8_vk_set_indices(sb->ib_va);
#endif
    }

    uint32_t run_start = 0u, run_len = 0u;
    for (uint32_t r = 0; r <= 256u; ++r) {
        int valid = (r < 256u) && (((sb->vs_cf_valid[r >> 6] >> (r & 63u)) & 1ull) != 0ull);
        if (valid) {
            if (run_len == 0u) run_start = r;
            run_len++;
            g_vk_live.vs_cf_valid[r >> 6] |= (1ull << (r & 63u));
            memcpy(g_vk_live.vs_cf[r], sb->vs_cf[r], 16u);
            memcpy(g_vs_const_f[r], sb->vs_cf[r], 16u);
        } else if (run_len > 0u) {
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_f(0, run_start, &g_vs_const_f[run_start][0], run_len);
#endif
            run_len = 0u;
        }
    }
    run_len = 0u;
    for (uint32_t r = 0; r <= 224u; ++r) {
        int valid = (r < 224u) && (((sb->ps_cf_valid[r >> 6] >> (r & 63u)) & 1ull) != 0ull);
        if (valid) {
            if (run_len == 0u) run_start = r;
            run_len++;
            g_vk_live.ps_cf_valid[r >> 6] |= (1ull << (r & 63u));
            memcpy(g_vk_live.ps_cf[r], sb->ps_cf[r], 16u);
            memcpy(g_ps_const_f[r], sb->ps_cf[r], 16u);
        } else if (run_len > 0u) {
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_f(1, run_start, &g_ps_const_f[run_start][0], run_len);
#endif
            run_len = 0u;
        }
    }
    for (uint32_t r = 0; r < 16u; ++r) {
        if ((sb->vs_ci_valid >> r) & 1u) {
            g_vk_live.vs_ci_valid |= (uint16_t)(1u << r);
            memcpy(g_vk_live.vs_ci[r], sb->vs_ci[r], 16u);
            memcpy(g_vs_const_i[r], sb->vs_ci[r], 16u);
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_i(0, r, g_vs_const_i[r], 1u);
#endif
        }
        if ((sb->ps_ci_valid >> r) & 1u) {
            g_vk_live.ps_ci_valid |= (uint16_t)(1u << r);
            memcpy(g_vk_live.ps_ci[r], sb->ps_ci[r], 16u);
            memcpy(g_ps_const_i[r], sb->ps_ci[r], 16u);
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_i(1, r, g_ps_const_i[r], 1u);
#endif
        }
        if ((sb->vs_cb_valid >> r) & 1u) {
            g_vk_live.vs_cb_valid |= (uint16_t)(1u << r);
            g_vk_live.vs_cb[r] = sb->vs_cb[r];
            g_vs_const_b[r] = sb->vs_cb[r];
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_b(0, r, (const int32_t *)&g_vs_const_b[r], 1u);
#endif
        }
        if ((sb->ps_cb_valid >> r) & 1u) {
            g_vk_live.ps_cb_valid |= (uint16_t)(1u << r);
            g_vk_live.ps_cb[r] = sb->ps_cb[r];
            g_ps_const_b[r] = sb->ps_cb[r];
#ifdef DW8_ENABLE_VK_ADRENO
            if (vk_on) dw8_vk_set_shader_const_b(1, r, (const int32_t *)&g_ps_const_b[r], 1u);
#endif
        }
    }
}
#endif

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
static uint64_t g_combat_skeleton_nan_total = 0ULL;

uint64_t dw8_combat_d3d9_scan_vs_floats(const float *data, size_t float_count) {
    if (!data || float_count == 0u) return 0ULL;
    uint64_t bad = 0ULL;
    for (size_t i = 0u; i < float_count; ++i) {
        uint32_t bits = 0u;
        memcpy(&bits, &data[i], sizeof(bits));
        if ((bits & 0x7F800000u) == 0x7F800000u) {
            bad++;
        }
    }
    if (bad > 0ULL) {
        __atomic_fetch_add(&g_combat_skeleton_nan_total, bad, __ATOMIC_RELAXED);
    }
    return bad;
}

static void dw8_combat_d3d9_check_vs_const_upload(uint32_t vec4_count, const float *data) {
    if (!data || vec4_count == 0u) return;
    /* KTGL 3x4 skinning bone matrix palettes (`vCtrl`, float3x4[N]) always upload
     * multiples of 3 vec4 registers: check every non-finite IEEE-754 float verbatim.
     * Non-3x4 auxiliary blocks (e.g. 16-vec4 `fBW` c96..c111 packing int32 -1 = 0xFFFFFFFF
     * in c97.w) still flag any arithmetic NaN or +/-Inf (bits != 0xFFFFFFFFu). */
    if (vec4_count >= 3u && (vec4_count % 3u) == 0u) {
        (void)dw8_combat_d3d9_scan_vs_floats(data, (size_t)vec4_count * 4u);
        return;
    }
    uint64_t bad = 0ULL;
    size_t n = (size_t)vec4_count * 4u;
    for (size_t i = 0u; i < n; ++i) {
        uint32_t bits = 0u;
        memcpy(&bits, &data[i], sizeof(bits));
        if ((bits & 0x7F800000u) == 0x7F800000u && bits != 0xFFFFFFFFu) {
            bad++;
        }
    }
    if (bad > 0ULL) {
        __atomic_fetch_add(&g_combat_skeleton_nan_total, bad, __ATOMIC_RELAXED);
    }
}

uint64_t dw8_combat_d3d9_get_skeleton_nan_count(void) {
    return __atomic_load_n(&g_combat_skeleton_nan_total, __ATOMIC_RELAXED);
}

uint64_t dw8_combat_d3d9_get_and_reset_skeleton_nan_count(void) {
    return __atomic_exchange_n(&g_combat_skeleton_nan_total, 0ULL, __ATOMIC_RELAXED);
}
#endif

void dw8_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (!is_ps) {
        dw8_combat_d3d9_check_vs_const_upload(vec4_count, data);
    }
#endif
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (!d3d9_sc_is_sb_recording()) {
        float (*dst)[4] = is_ps ? g_ps_const_f : g_vs_const_f;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    }
    dw8_dxvk_set_shader_const_f(is_ps, start_reg, data, vec4_count);
#else
    if (d3d9_sc_is_sb_recording()) {
        float (*dst)[4] = is_ps ? g_vk_sb_rec.ps_cf : g_vk_sb_rec.vs_cf;
        uint64_t *vbits = is_ps ? g_vk_sb_rec.ps_cf_valid : g_vk_sb_rec.vs_cf_valid;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
        for (uint32_t i = 0; i < vec4_count; ++i) {
            uint32_t r = start_reg + i;
            vbits[r >> 6] |= (1ull << (r & 63u));
        }
        return;
    }
    float (*dst)[4]  = is_ps ? g_ps_const_f : g_vs_const_f;
    float (*ldst)[4] = is_ps ? g_vk_live.ps_cf : g_vk_live.vs_cf;
    uint64_t *lbits  = is_ps ? g_vk_live.ps_cf_valid : g_vk_live.vs_cf_valid;
    memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    memcpy(ldst[start_reg], data, (size_t)vec4_count * 16u);
    for (uint32_t i = 0; i < vec4_count; ++i) {
        uint32_t r = start_reg + i;
        lbits[r >> 6] |= (1ull << (r & 63u));
    }
#ifdef DW8_ENABLE_VK_ADRENO
    dw8_vk_set_shader_const_f(is_ps, start_reg, data, vec4_count);
#endif
#endif
}

void dw8_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (!d3d9_sc_is_sb_recording()) {
        int32_t (*dst)[4] = is_ps ? g_ps_const_i : g_vs_const_i;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    }
    dw8_dxvk_set_shader_const_i(is_ps, start_reg, data, vec4_count);
#else
    if (d3d9_sc_is_sb_recording()) {
        int32_t (*dst)[4] = is_ps ? g_vk_sb_rec.ps_ci : g_vk_sb_rec.vs_ci;
        uint16_t *vbits   = is_ps ? &g_vk_sb_rec.ps_ci_valid : &g_vk_sb_rec.vs_ci_valid;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
        for (uint32_t i = 0; i < vec4_count; ++i) *vbits |= (uint16_t)(1u << (start_reg + i));
        return;
    }
    int32_t (*dst)[4]  = is_ps ? g_ps_const_i : g_vs_const_i;
    int32_t (*ldst)[4] = is_ps ? g_vk_live.ps_ci : g_vk_live.vs_ci;
    uint16_t *lbits    = is_ps ? &g_vk_live.ps_ci_valid : &g_vk_live.vs_ci_valid;
    memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    memcpy(ldst[start_reg], data, (size_t)vec4_count * 16u);
    for (uint32_t i = 0; i < vec4_count; ++i) *lbits |= (uint16_t)(1u << (start_reg + i));
#ifdef DW8_ENABLE_VK_ADRENO
    dw8_vk_set_shader_const_i(is_ps, start_reg, data, vec4_count);
#endif
#endif
}

void dw8_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    if (!data || count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (!d3d9_sc_is_sb_recording()) {
        uint32_t *dst = is_ps ? g_ps_const_b : g_vs_const_b;
        memcpy(&dst[start_reg], data, (size_t)count * 4u);
    }
    dw8_dxvk_set_shader_const_b(is_ps, start_reg, data, count);
#else
    if (d3d9_sc_is_sb_recording()) {
        uint32_t *dst   = is_ps ? g_vk_sb_rec.ps_cb : g_vk_sb_rec.vs_cb;
        uint16_t *vbits = is_ps ? &g_vk_sb_rec.ps_cb_valid : &g_vk_sb_rec.vs_cb_valid;
        memcpy(&dst[start_reg], data, (size_t)count * 4u);
        for (uint32_t i = 0; i < count; ++i) *vbits |= (uint16_t)(1u << (start_reg + i));
        return;
    }
    uint32_t *dst   = is_ps ? g_ps_const_b : g_vs_const_b;
    uint32_t *ldst  = is_ps ? g_vk_live.ps_cb : g_vk_live.vs_cb;
    uint16_t *lbits = is_ps ? &g_vk_live.ps_cb_valid : &g_vk_live.vs_cb_valid;
    memcpy(&dst[start_reg], data, (size_t)count * 4u);
    memcpy(&ldst[start_reg], data, (size_t)count * 4u);
    for (uint32_t i = 0; i < count; ++i) *lbits |= (uint16_t)(1u << (start_reg + i));
#ifdef DW8_ENABLE_VK_ADRENO
    dw8_vk_set_shader_const_b(is_ps, start_reg, (const int32_t *)data, count);
#endif
#endif
}

static inline int d3d9_sc_ready_locked(uint32_t dev_va) {
    if (__builtin_expect(g_sc.in_sb_recording != 0, 0)) return 0;
    if (__builtin_expect(g_sc.dev_va != dev_va, 0)) {
        d3d9_sc_invalidate_all_locked(dev_va);
    }
    return 1;
}

static void d3d9_sc_scrub_destroyed_obj(uint32_t guest_va) {
    if (!guest_va) return;
    pthread_mutex_lock(&g_sc_mtx);
    g_sc.epoch++;
    if (g_sc.dev_va == guest_va) {
        d3d9_sc_invalidate_all_locked(0u);
        pthread_mutex_unlock(&g_sc_mtx);
        return;
    }
    if (g_sc.tex_valid) {
        for (uint32_t s = 0; s < DW8_SC_MAX_SAMPLERS; ++s) {
            if ((g_sc.tex_valid & (1u << s)) && g_sc.tex_va[s] == guest_va) {
                g_sc.tex_valid &= ~(1u << s);
            }
        }
    }
    if (g_sc.stream_valid) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if ((g_sc.stream_valid & (uint16_t)(1u << s)) && g_sc.stream_vb[s] == guest_va) {
                g_sc.stream_valid &= (uint16_t)~(1u << s);
            }
        }
    }
    if (g_sc.ib_valid && g_sc.ib_va == guest_va) g_sc.ib_valid = 0;
    if (g_sc.vs_valid && g_sc.vs_va == guest_va) g_sc.vs_valid = 0;
    if (g_sc.ps_valid && g_sc.ps_va == guest_va) g_sc.ps_va = 0, g_sc.ps_valid = 0;
    if (g_sc.vdecl_valid && g_sc.vdecl_va == guest_va) g_sc.vdecl_valid = 0;
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    for (uint32_t s = 0; s < DW8_SC_MAX_SAMPLERS; ++s) {
        if (g_vk_live.tex_va[s] == guest_va) g_vk_live.tex_va[s] = 0u;
    }
    for (uint32_t s = 0; s < 16u; ++s) {
        if (g_vk_live.stream_vb[s] == guest_va) {
            g_vk_live.stream_vb[s] = 0u;
            g_vk_live.stream_off[s] = 0u;
            g_vk_live.stream_stride[s] = 0u;
        }
    }
    if (g_vk_live.ib_va == guest_va) g_vk_live.ib_va = 0u;
    if (g_vk_live.vs_va == guest_va) g_vk_live.vs_va = 0u;
    if (g_vk_live.ps_va == guest_va) g_vk_live.ps_va = 0u;
    if (g_vk_live.vdecl_va == guest_va) g_vk_live.vdecl_va = 0u;
#endif
    pthread_mutex_unlock(&g_sc_mtx);
}

void dw8_d3d9_get_state_filter_stats(uint64_t *out_calls, uint64_t *out_hits) {
    pthread_mutex_lock(&g_sc_mtx);
    if (out_calls) *out_calls = g_stat_state_calls;
    if (out_hits)  *out_hits  = g_stat_state_hits;
    pthread_mutex_unlock(&g_sc_mtx);
}

/* Optional per-frame CPU/wall telemetry when DW8_FRAME_STATS_CSV=<path> is set (zero overhead when unset) */
static FILE    *g_frame_csv = NULL;
static int      g_frame_csv_inited = 0;
static uint64_t g_prev_wall_ns = 0;
static uint64_t g_prev_cpu_ns  = 0;

static uint64_t dw8_now_ns(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void dw8_frame_csv_close(void) {
    if (g_frame_csv) {
        fflush(g_frame_csv);
        fclose(g_frame_csv);
        g_frame_csv = NULL;
    }
}

void dw8_d3d9_set_max_frames(uint32_t max_frames) {
    g_d3d9_max_frames = max_frames;
}

uint32_t dw8_d3d9_get_frame_count(void) {
    return g_d3d9_frames;
}

uint32_t dw8_d3d9_get_last_frame_draws(void) {
    return g_last_frame_draws;
}

uint32_t dw8_d3d9_get_peak_frame_draws(void) {
    return g_peak_frame_draws;
}

uint32_t dw8_d3d9_get_active_ib_count(void) {
    return g_stat_ib;
}

void dw8_d3d9_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_set_dump_frame(frame_num, ppm_path);
#elif defined(DW8_ENABLE_VK_ADRENO)
    dw8_vk_set_dump_frame(frame_num, ppm_path);
#else
    (void)frame_num;
    (void)ppm_path;
#endif
}

void dw8_d3d9_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_add_dump_frame(frame_num, ppm_path);
#elif defined(DW8_ENABLE_VK_ADRENO)
    dw8_vk_add_dump_frame(frame_num, ppm_path);
#else
    (void)frame_num;
    (void)ppm_path;
#endif
}

void dw8_d3d9_print_stats(void) {
    uint32_t total_draws = g_stat_draws + __atomic_load_n(&g_draws_this_frame, __ATOMIC_RELAXED);
    double hit_pct = g_stat_state_calls ? (100.0 * (double)g_stat_state_hits / (double)g_stat_state_calls) : 0.0;
    fprintf(stderr,
            "[d3d9] Stats: frames=%u draws=%u (last_frame=%u peak=%u@f%u) textures=%u VBs=%u IBs=%u RTs=%u VS=%u PS=%u VDecls=%u state_filter=%llu/%llu (%.1f%% skipped)\n",
            g_d3d9_frames, total_draws, g_last_frame_draws, g_peak_frame_draws, g_peak_frame_num,
            g_stat_tex, g_stat_vb, g_stat_ib, g_stat_rt, g_stat_vs, g_stat_ps, g_stat_vdecl,
            (unsigned long long)g_stat_state_hits, (unsigned long long)g_stat_state_calls, hit_pct);
    dw8_d3d9_ctab_print_stats();
    dw8_xaudio2_print_stats();
    dw8_vcomp_print_stats();
    {
        dw8_heap_stats_t hs;
        dw8_heap_get_stats(&hs);
        uint64_t pc_lookups = 0, pc_hits = 0;
        uint32_t fadv_rnd = 0;
        dw8_win32_get_path_cache_stats(&pc_lookups, &pc_hits, &fadv_rnd);
        double pc_pct = pc_lookups ? (100.0 * (double)pc_hits / (double)pc_lookups) : 0.0;
        fprintf(stderr,
                "[mem] Stats: heap_span=%.2f MiB committed=%.2f MiB free_blocks=%u free=%.2f MiB coalesced=%llu dontneed=%llu (%.2f MiB)\n",
                (double)(hs.cursor_va - DW8_HEAP_BASE) / (1024.0 * 1024.0),
                (double)(hs.committed_va - DW8_HEAP_BASE) / (1024.0 * 1024.0),
                hs.free_blocks, (double)hs.free_bytes / (1024.0 * 1024.0),
                (unsigned long long)hs.coalesce_merges,
                (unsigned long long)hs.dontneed_calls,
                (double)hs.dontneed_bytes / (1024.0 * 1024.0));
        fprintf(stderr,
                "[file] Stats: path_cache=%llu/%llu (%.1f%% hit) fadvise_random=%u\n",
                (unsigned long long)pc_hits, (unsigned long long)pc_lookups, pc_pct, fadv_rnd);
    }
}

/* C bridge to runtime/d3d9_bridge/d3dx9_math.cpp */
extern void *dw8_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2);
extern void *dw8_d3dx9_matrix_inverse(void *out, float *out_det, const void *m);
extern void *dw8_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle);
extern void *dw8_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up);
extern void *dw8_d3dx9_quaternion_rotation_matrix(void *out, const void *m);
extern void *dw8_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3);

/* ============================================================================
 * Generic __stdcall S_OK return helpers by exact argument count (including this)
 * ============================================================================ */
#define DEF_D3D_STUB(NAME, N, ID) static void NAME(CPU *c) { dw8_stub_hit((ID), DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_D3D_STUB(d3d_res_ok_1, 1, DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD)
DEF_D3D_STUB(d3d_res_ok_2, 2, DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD)
DEF_D3D_STUB(d3d_res_ok_4, 4, DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD)
DEF_D3D_STUB(d3d_res_ok_5, 5, DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD)
DEF_D3D_STUB(d3d_tex_autogen_1, 1, DW8_STUB_D3D9TEX_AUTOGEN_FILTER_TYPE)
DEF_D3D_STUB(d3d_tex_autogen_2, 2, DW8_STUB_D3D9TEX_AUTOGEN_FILTER_TYPE)
DEF_D3D_STUB(d3d_query_ok_1, 1, DW8_STUB_D3D9QUERY_STUB)
DEF_D3D_STUB(d3d_shader_ok_1, 1, DW8_STUB_D3D9SHADER_DECL_STUB)
DEF_D3D_STUB(d3d_shader_ok_2, 2, DW8_STUB_D3D9SHADER_DECL_STUB)
DEF_D3D_STUB(d3d9_reg_sw_dev, 2, DW8_STUB_D3D9_REGISTER_SOFTWARE_DEVICE)
DEF_D3D_STUB(d3d_surf_get_dc, 2, DW8_STUB_D3D9SURF_GET_DC)
DEF_D3D_STUB(d3d_surf_rel_dc, 2, DW8_STUB_D3D9SURF_RELEASE_DC)
DEF_D3D_STUB(d3d_dev_set_cursor_props, 4, DW8_STUB_D3D9DEV_SET_CURSOR_PROPERTIES)
DEF_D3D_STUB(d3d_dev_set_cursor_pos, 4, DW8_STUB_D3D9DEV_SET_CURSOR_POSITION)
DEF_D3D_STUB(d3d_dev_show_cursor, 2, DW8_STUB_D3D9DEV_SHOW_CURSOR)
DEF_D3D_STUB(d3d_dev_create_swapchain, 3, DW8_STUB_D3D9DEV_CREATE_ADDITIONAL_SWAP_CHAIN)
DEF_D3D_STUB(d3d_dev_get_swapchain, 3, DW8_STUB_D3D9DEV_GET_SWAP_CHAIN)
DEF_D3D_STUB(d3d_dev_get_num_swapchains, 1, DW8_STUB_D3D9DEV_GET_NUMBER_OF_SWAP_CHAINS)
DEF_D3D_STUB(d3d_dev_get_raster_status, 3, DW8_STUB_D3D9DEV_GET_RASTER_STATUS)
DEF_D3D_STUB(d3d_dev_set_dialog_mode, 2, DW8_STUB_D3D9DEV_SET_DIALOG_BOX_MODE)
DEF_D3D_STUB(d3d_dev_get_frontbuf_data, 3, DW8_STUB_D3D9DEV_GET_FRONT_BUFFER_DATA)
DEF_D3D_STUB(d3d_dev_mul_transform, 3, DW8_STUB_D3D9DEV_MULTIPLY_TRANSFORM)
DEF_D3D_STUB(d3d_dev_set_material, 2, DW8_STUB_D3D9DEV_SET_MATERIAL)
DEF_D3D_STUB(d3d_dev_get_material, 2, DW8_STUB_D3D9DEV_GET_MATERIAL)
DEF_D3D_STUB(d3d_dev_set_light, 3, DW8_STUB_D3D9DEV_SET_LIGHT)
DEF_D3D_STUB(d3d_dev_get_light, 3, DW8_STUB_D3D9DEV_GET_LIGHT)
DEF_D3D_STUB(d3d_dev_light_enable, 3, DW8_STUB_D3D9DEV_LIGHT_ENABLE)
DEF_D3D_STUB(d3d_dev_get_light_enable, 3, DW8_STUB_D3D9DEV_GET_LIGHT_ENABLE)
DEF_D3D_STUB(d3d_dev_set_clip_status, 2, DW8_STUB_D3D9DEV_SET_CLIP_STATUS)
DEF_D3D_STUB(d3d_dev_get_clip_status, 2, DW8_STUB_D3D9DEV_GET_CLIP_STATUS)
DEF_D3D_STUB(d3d_dev_set_pal_entries, 3, DW8_STUB_D3D9DEV_SET_PALETTE_ENTRIES)
DEF_D3D_STUB(d3d_dev_get_pal_entries, 3, DW8_STUB_D3D9DEV_GET_PALETTE_ENTRIES)
DEF_D3D_STUB(d3d_dev_set_cur_tex_pal, 2, DW8_STUB_D3D9DEV_SET_CURRENT_TEXTURE_PALETTE)
DEF_D3D_STUB(d3d_dev_get_cur_tex_pal, 2, DW8_STUB_D3D9DEV_GET_CURRENT_TEXTURE_PALETTE)
DEF_D3D_STUB(d3d_dev_set_sw_vp, 2, DW8_STUB_D3D9DEV_SET_SW_VERTEX_PROCESSING)
DEF_D3D_STUB(d3d_dev_get_sw_vp, 1, DW8_STUB_D3D9DEV_GET_SW_VERTEX_PROCESSING)
DEF_D3D_STUB(d3d_dev_set_npatch_mode, 2, DW8_STUB_D3D9DEV_SET_NPATCH_MODE)
DEF_D3D_STUB(d3d_dev_get_npatch_mode, 1, DW8_STUB_D3D9DEV_GET_NPATCH_MODE)
DEF_D3D_STUB(d3d_dev_process_verts, 7, DW8_STUB_D3D9DEV_PROCESS_VERTICES)
DEF_D3D_STUB(d3d_dev_draw_rect_patch, 4, DW8_STUB_D3D9DEV_DRAW_RECT_PATCH)
DEF_D3D_STUB(d3d_dev_draw_tri_patch, 4, DW8_STUB_D3D9DEV_DRAW_TRI_PATCH)
DEF_D3D_STUB(d3d_dev_delete_patch, 2, DW8_STUB_D3D9DEV_DELETE_PATCH)
#undef DEF_D3D_STUB

static inline int is_valid_guest_com_va_c(uint32_t va);
static uint32_t g_vk_backbuf_surf_va = 0u;
static uint32_t g_vk_def_ds_surf_va  = 0u;
static uint32_t g_vtbl_d3d9          = 0u;
static uint32_t g_vtbl_device        = 0u;
static uint32_t g_vtbl_surface       = 0u;
static uint32_t g_vtbl_texture       = 0u;
static uint32_t g_vtbl_cubetex       = 0u;
static uint32_t g_vtbl_voltex        = 0u;
static uint32_t g_vtbl_volume        = 0u;
static uint32_t g_vtbl_buffer        = 0u;
static uint32_t g_vtbl_ibuffer       = 0u;
static uint32_t g_vtbl_ibuffer32     = 0u;

#if !defined(DW8_ENABLE_DXVK_NATIVE)
static inline void d3d_com_addref_va(uint32_t va) {
    if (is_valid_guest_com_va_c(va)) {
        __atomic_add_fetch((uint32_t *)DW8_PTR(va + 0x18u), 1u, __ATOMIC_RELAXED);
    }
}
#ifdef DW8_ENABLE_VK_ADRENO
static inline void d3d_com_release_va(uint32_t va) {
    if (!is_valid_guest_com_va_c(va)) return;
    if (va == g_active_d3d9_va || va == g_active_dev_va ||
        va == g_vk_backbuf_surf_va || va == g_vk_def_ds_surf_va) {
        return;
    }
    uint32_t prev = __atomic_load_n((uint32_t *)DW8_PTR(va + 0x18u), __ATOMIC_RELAXED);
    if (prev == 0u) return;
    uint32_t rc = __atomic_sub_fetch((uint32_t *)DW8_PTR(va + 0x18u), 1u, __ATOMIC_ACQ_REL);
    if (rc == 0u) {
        uint32_t vtbl = rd32(va);
        if (dw8_vk_active_fast()) dw8_vk_release_resource(va);
        if (vtbl != g_vtbl_d3d9 && vtbl != g_vtbl_device) {
            dw8_d3d9_recycle_guest_obj(va);
        } else {
            d3d9_sc_scrub_destroyed_obj(va);
        }
    }
}
#endif
#endif

static void d3d_unknown_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t ppv  = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) dw8_dxvk_addref(self);
#else
    d3d_com_addref_va(self);
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void d3d_unknown_addref(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_addref(self));
        return;
    }
#else
    if (is_valid_guest_com_va_c(self)) {
        uint32_t rc = __atomic_add_fetch((uint32_t *)DW8_PTR(self + 0x18u), 1u, __ATOMIC_RELAXED);
        DW8_RET_STDCALL(c, 1, rc);
        return;
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, 2u);
}

static void d3d_unknown_release(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_release(self));
        return;
    }
#else
    if (is_valid_guest_com_va_c(self)) {
        int immortal = (self == g_vk_backbuf_surf_va || self == g_vk_def_ds_surf_va);
#ifdef DW8_ENABLE_VK_ADRENO
        if (self == g_active_d3d9_va || self == g_active_dev_va) immortal = 1;
#endif
        if (immortal) {
            uint32_t rc = __atomic_load_n((uint32_t *)DW8_PTR(self + 0x18u), __ATOMIC_RELAXED);
            DW8_RET_STDCALL(c, 1, rc > 1u ? __atomic_sub_fetch((uint32_t *)DW8_PTR(self + 0x18u), 1u, __ATOMIC_ACQ_REL) : 1u);
            return;
        }
        uint32_t prev = __atomic_load_n((uint32_t *)DW8_PTR(self + 0x18u), __ATOMIC_RELAXED);
        uint32_t rc = prev;
        if (prev > 0u) {
            rc = __atomic_sub_fetch((uint32_t *)DW8_PTR(self + 0x18u), 1u, __ATOMIC_ACQ_REL);
            if (rc == 0u) {
                uint32_t vtbl = rd32(self);
#ifdef DW8_ENABLE_VK_ADRENO
                if (dw8_vk_active_fast()) dw8_vk_release_resource(self);
#endif
                if (vtbl != g_vtbl_d3d9 && vtbl != g_vtbl_device) {
                    dw8_d3d9_recycle_guest_obj(self);
                } else {
                    d3d9_sc_scrub_destroyed_obj(self);
                }
            }
        }
        DW8_RET_STDCALL(c, 1, rc);
        return;
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, 1u);
}

static void d3d_res_GetDevice(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t out  = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t dev_va = 0;
        uint32_t hr = dw8_dxvk_res_get_device(self, &dev_va);
        if (out) wr32(out, dev_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    (void)self;
    if (out) {
        if (g_active_dev_va) d3d_com_addref_va(g_active_dev_va);
        wr32(out, g_active_dev_va);
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
    return;
#endif
    (void)self; (void)out;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void d3d_res_GetType(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_get_resource_type(self));
        return;
    }
#endif
    if (is_valid_guest_com_va_c(self)) {
        uint32_t vtbl = rd32(self);
        if (vtbl == g_vtbl_surface)   { DW8_RET_STDCALL(c, 1, 1u /* D3DRTYPE_SURFACE */); return; }
        if (vtbl == g_vtbl_volume)    { DW8_RET_STDCALL(c, 1, 2u /* D3DRTYPE_VOLUME */); return; }
        if (vtbl == g_vtbl_texture)   { DW8_RET_STDCALL(c, 1, 3u /* D3DRTYPE_TEXTURE */); return; }
        if (vtbl == g_vtbl_voltex)    { DW8_RET_STDCALL(c, 1, 4u /* D3DRTYPE_VOLUMETEXTURE */); return; }
        if (vtbl == g_vtbl_cubetex)   { DW8_RET_STDCALL(c, 1, 5u /* D3DRTYPE_CUBETEXTURE */); return; }
        if (vtbl == g_vtbl_buffer)    { DW8_RET_STDCALL(c, 1, 6u /* D3DRTYPE_VERTEXBUFFER */); return; }
        if (vtbl == g_vtbl_ibuffer || vtbl == g_vtbl_ibuffer32) {
            DW8_RET_STDCALL(c, 1, 7u /* D3DRTYPE_INDEXBUFFER */);
            return;
        }
    }
    DW8_RET_STDCALL(c, 1, 1u);
}

/* ============================================================================
 * Guest D3D9 Resource COM objects + slot freelist
 * Guest layout (32 bytes):
 *   +0x00: vtbl
 *   +0x04: data_va (backing guest heap memory in stub mode)
 *   +0x08: data_size (bytes)
 *   +0x0C: width / length
 *   +0x10: height
 *   +0x14: format
 * ============================================================================ */
static uint32_t g_vtbl_shader     = 0;
static uint32_t g_vtbl_stateblock = 0;
static uint32_t g_vtbl_query      = 0;

static uint32_t get_surface_vtbl(void);
static uint32_t get_texture_vtbl(void);
static uint32_t get_cubetex_vtbl(void);
static uint32_t get_voltex_vtbl(void);
static uint32_t get_volume_vtbl(void);
static uint32_t get_buffer_vtbl(void);
static uint32_t get_ibuffer_vtbl(int is_32);
static uint32_t get_shader_vtbl(void);
static uint32_t get_stateblock_vtbl(void);
static uint32_t get_query_vtbl(void);
static uint32_t get_d3d9_vtbl(void);
static uint32_t get_device_vtbl(void);

#define DW8_COM_FREELIST_CAP 16384
static pthread_mutex_t g_com_fl_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_com_freelist[DW8_COM_FREELIST_CAP];
static uint32_t        g_com_freelist_cnt = 0;

static uint32_t alloc_d3d_res(uint32_t vtbl, uint32_t backing_bytes, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t obj = 0;
    pthread_mutex_lock(&g_com_fl_mtx);
    if (g_com_freelist_cnt > 0) {
        obj = g_com_freelist[--g_com_freelist_cnt];
    }
    pthread_mutex_unlock(&g_com_fl_mtx);
    if (!obj) {
        obj = dw8_com_alloc(32u);
    }
    uint32_t buf = backing_bytes ? dw8_heap_alloc(backing_bytes, 1) : 0;
    memset(DW8_PTR(obj), 0, 32u);
    wr32(obj + 0x00, vtbl);
    wr32(obj + 0x04, buf);
    wr32(obj + 0x08, backing_bytes);
    wr32(obj + 0x0C, w);
    wr32(obj + 0x10, h);
    wr32(obj + 0x14, fmt);
    wr32(obj + 0x18, 1u);          /* refcnt = 1 */
    wr32(obj + 0x1Cu, 0xFFFFFFFFu); /* type-specific aux field */
    return obj;
}

uint32_t dw8_d3d9_alloc_guest_obj(dw8_d3d9_obj_kind_t kind, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t vtbl = 0;
    switch (kind) {
        case DW8_D3D9_KIND_D3D9:        vtbl = get_d3d9_vtbl();       break;
        case DW8_D3D9_KIND_DEVICE:      vtbl = get_device_vtbl();     break;
        case DW8_D3D9_KIND_SURFACE:     vtbl = get_surface_vtbl();    break;
        case DW8_D3D9_KIND_TEXTURE:     vtbl = get_texture_vtbl();    break;
        case DW8_D3D9_KIND_CUBETEXTURE: vtbl = get_cubetex_vtbl();    break;
        case DW8_D3D9_KIND_VOLTEXTURE:  vtbl = get_voltex_vtbl();     break;
        case DW8_D3D9_KIND_VOLUME:      vtbl = get_volume_vtbl();     break;
        case DW8_D3D9_KIND_VBUFFER:     vtbl = get_buffer_vtbl();     break;
        case DW8_D3D9_KIND_IBUFFER:
            if (!fmt) fmt = 101u;
            vtbl = get_ibuffer_vtbl(fmt == 102u);
            break;
        case DW8_D3D9_KIND_STATEBLOCK:  vtbl = get_stateblock_vtbl(); break;
        case DW8_D3D9_KIND_QUERY:       vtbl = get_query_vtbl();      break;
        case DW8_D3D9_KIND_VDECL:
        case DW8_D3D9_KIND_VSHADER:
        case DW8_D3D9_KIND_PSHADER:
        default:                        vtbl = get_shader_vtbl();     break;
    }
    return alloc_d3d_res(vtbl, 0, w, h, fmt);
}

/* ============================================================================
 * Host-side subresource -> parent lookup side-table (M2.6a / NEW-B05)
 * Strictly outside the frozen 32-byte guest COM header (+0x1C remains free of
 * Volume depth / Pack-7 glyph collisions; test_d3d9_com_header_no_glyph_collision green).
 * ============================================================================ */
#define DW8_SUBRES_PARENT_CAP       16384u
#define DW8_SUBRES_PARENT_EMPTY     0u
#define DW8_SUBRES_PARENT_TOMBSTONE 0xFFFFFFFFu

_Static_assert((DW8_SUBRES_PARENT_CAP & (DW8_SUBRES_PARENT_CAP - 1u)) == 0u,
               "DW8_SUBRES_PARENT_CAP must be a power of two");

typedef struct {
    uint32_t subres_va; /* 0 = EMPTY, 0xFFFFFFFFu = TOMBSTONE */
    uint32_t parent_va;
    uint16_t level;
    uint8_t  face;
    uint8_t  rtype;     /* parent D3DRESOURCETYPE: 3=TEXTURE, 4=VOLUMETEXTURE, 5=CUBETEXTURE */
} dw8_subres_parent_entry_t;

static pthread_mutex_t           g_subres_parent_mtx  = PTHREAD_MUTEX_INITIALIZER;
static uint32_t                  g_subres_parent_live = 0u;
static dw8_subres_parent_entry_t g_subres_parent[DW8_SUBRES_PARENT_CAP];

static inline uint32_t d3d9_subres_parent_slot(uint32_t va) {
    return (((va >> 4) * 2654435761u) >> 18) & (DW8_SUBRES_PARENT_CAP - 1u);
}

static void d3d9_subres_parent_set(uint32_t subres_va, uint32_t parent_va,
                                   uint8_t face, uint16_t level, uint8_t rtype) {
    if (!subres_va || subres_va == DW8_SUBRES_PARENT_TOMBSTONE || !parent_va) return;
    uint32_t start      = d3d9_subres_parent_slot(subres_va);
    uint32_t first_tomb = DW8_SUBRES_PARENT_CAP;
    pthread_mutex_lock(&g_subres_parent_mtx);
    for (uint32_t i = 0u; i < DW8_SUBRES_PARENT_CAP; ++i) {
        uint32_t idx = (start + i) & (DW8_SUBRES_PARENT_CAP - 1u);
        uint32_t cur = g_subres_parent[idx].subres_va;
        if (cur == subres_va) {
            g_subres_parent[idx].parent_va = parent_va;
            g_subres_parent[idx].level     = level;
            g_subres_parent[idx].face      = face;
            g_subres_parent[idx].rtype     = rtype;
            pthread_mutex_unlock(&g_subres_parent_mtx);
            return;
        }
        if (cur == DW8_SUBRES_PARENT_TOMBSTONE) {
            if (first_tomb == DW8_SUBRES_PARENT_CAP) first_tomb = idx;
            continue;
        }
        if (cur == DW8_SUBRES_PARENT_EMPTY) {
            uint32_t ins = (first_tomb != DW8_SUBRES_PARENT_CAP) ? first_tomb : idx;
            g_subres_parent[ins].subres_va = subres_va;
            g_subres_parent[ins].parent_va = parent_va;
            g_subres_parent[ins].level     = level;
            g_subres_parent[ins].face      = face;
            g_subres_parent[ins].rtype     = rtype;
            __atomic_fetch_add(&g_subres_parent_live, 1u, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_subres_parent_mtx);
            return;
        }
    }
    if (first_tomb != DW8_SUBRES_PARENT_CAP) {
        g_subres_parent[first_tomb].subres_va = subres_va;
        g_subres_parent[first_tomb].parent_va = parent_va;
        g_subres_parent[first_tomb].level     = level;
        g_subres_parent[first_tomb].face      = face;
        g_subres_parent[first_tomb].rtype     = rtype;
        __atomic_fetch_add(&g_subres_parent_live, 1u, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_subres_parent_mtx);
}

static int d3d9_subres_parent_get(uint32_t subres_va, dw8_subres_parent_entry_t *out) {
    if (__builtin_expect(!subres_va || subres_va == DW8_SUBRES_PARENT_TOMBSTONE, 0)) return 0;
    if (__builtin_expect(__atomic_load_n(&g_subres_parent_live, __ATOMIC_ACQUIRE) == 0u, 1)) return 0;
    int found = 0;
    uint32_t start = d3d9_subres_parent_slot(subres_va);
    pthread_mutex_lock(&g_subres_parent_mtx);
    for (uint32_t i = 0u; i < DW8_SUBRES_PARENT_CAP; ++i) {
        uint32_t idx = (start + i) & (DW8_SUBRES_PARENT_CAP - 1u);
        uint32_t cur = g_subres_parent[idx].subres_va;
        if (cur == DW8_SUBRES_PARENT_EMPTY) break;
        if (cur == DW8_SUBRES_PARENT_TOMBSTONE) continue;
        if (cur == subres_va) {
            if (out) *out = g_subres_parent[idx];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_subres_parent_mtx);
    return found;
}

static void d3d9_subres_parent_scrub(uint32_t dead_va, int is_container_tex) {
    if (!dead_va || dead_va == DW8_SUBRES_PARENT_TOMBSTONE) return;
    if (__builtin_expect(__atomic_load_n(&g_subres_parent_live, __ATOMIC_ACQUIRE) == 0u, 1)) return;
    uint32_t start = d3d9_subres_parent_slot(dead_va);
    pthread_mutex_lock(&g_subres_parent_mtx);
    for (uint32_t i = 0u; i < DW8_SUBRES_PARENT_CAP; ++i) {
        uint32_t idx = (start + i) & (DW8_SUBRES_PARENT_CAP - 1u);
        uint32_t cur = g_subres_parent[idx].subres_va;
        if (cur == DW8_SUBRES_PARENT_EMPTY) break;
        if (cur == dead_va) {
            g_subres_parent[idx].subres_va = DW8_SUBRES_PARENT_TOMBSTONE;
            g_subres_parent[idx].parent_va = 0u;
            g_subres_parent[idx].level     = 0u;
            g_subres_parent[idx].face      = 0u;
            g_subres_parent[idx].rtype     = 0u;
            __atomic_fetch_sub(&g_subres_parent_live, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    if (is_container_tex && __atomic_load_n(&g_subres_parent_live, __ATOMIC_RELAXED) > 0u) {
        for (uint32_t idx = 0u; idx < DW8_SUBRES_PARENT_CAP; ++idx) {
            uint32_t cur = g_subres_parent[idx].subres_va;
            if (cur != DW8_SUBRES_PARENT_EMPTY &&
                cur != DW8_SUBRES_PARENT_TOMBSTONE &&
                g_subres_parent[idx].parent_va == dead_va) {
                g_subres_parent[idx].subres_va = DW8_SUBRES_PARENT_TOMBSTONE;
                g_subres_parent[idx].parent_va = 0u;
                g_subres_parent[idx].level     = 0u;
                g_subres_parent[idx].face      = 0u;
                g_subres_parent[idx].rtype     = 0u;
                __atomic_fetch_sub(&g_subres_parent_live, 1u, __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&g_subres_parent_mtx);
}

static void d3d9_subres_parent_clear_all(void) {
    pthread_mutex_lock(&g_subres_parent_mtx);
    memset(g_subres_parent, 0, sizeof(g_subres_parent));
    __atomic_store_n(&g_subres_parent_live, 0u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_subres_parent_mtx);
}

/* ============================================================================
 * Persistent vk_adreno backbuffer / depth-stencil / level-0 surface cache
 * ============================================================================ */
#define DW8_VK_SURF0_CAP 2048u
typedef struct {
    uint32_t tex_va;
    uint32_t surf_va;
} dw8_vk_surf0_entry_t;

static pthread_mutex_t      g_vk_surf_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t             g_vk_cur_rt_surf[4]  = {0u, 0u, 0u, 0u};
static uint32_t             g_vk_cur_ds_surf     = 0u;
static dw8_vk_surf0_entry_t g_vk_surf0[DW8_VK_SURF0_CAP];

static inline int is_valid_guest_com_va_c(uint32_t va);

static void vk_surf0_on_recycle(uint32_t dead_va) {
    if (!dead_va) return;
    uint32_t drop_children[8];
    uint32_t drop_cnt = 0u;
    pthread_mutex_lock(&g_vk_surf_mtx);
    for (uint32_t i = 0; i < DW8_VK_SURF0_CAP; ++i) {
        if (g_vk_surf0[i].tex_va == dead_va) {
            uint32_t child = g_vk_surf0[i].surf_va;
            g_vk_surf0[i].tex_va = 0u;
            g_vk_surf0[i].surf_va = 0u;
            if (child && drop_cnt < 8u) drop_children[drop_cnt++] = child;
        } else if (g_vk_surf0[i].surf_va == dead_va) {
            g_vk_surf0[i].tex_va = 0u;
            g_vk_surf0[i].surf_va = 0u;
        }
    }
    for (uint32_t r = 0; r < 4u; ++r) {
        if (g_vk_cur_rt_surf[r] == dead_va) g_vk_cur_rt_surf[r] = 0u;
    }
    if (g_vk_cur_ds_surf == dead_va) g_vk_cur_ds_surf = 0u;
    pthread_mutex_unlock(&g_vk_surf_mtx);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    for (uint32_t i = 0; i < drop_cnt; ++i) {
        d3d_com_release_va(drop_children[i]);
    }
#else
    (void)drop_children; (void)drop_cnt;
#endif
}

static uint32_t vk_surf0_lookup(uint32_t tex_va) {
    if (!tex_va) return 0u;
    uint32_t res = 0u;
    pthread_mutex_lock(&g_vk_surf_mtx);
    uint32_t slot = (tex_va >> 5) & (DW8_VK_SURF0_CAP - 1u);
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t idx = (slot + i) & (DW8_VK_SURF0_CAP - 1u);
        if (g_vk_surf0[idx].tex_va == tex_va) { res = g_vk_surf0[idx].surf_va; break; }
    }
    pthread_mutex_unlock(&g_vk_surf_mtx);
    return res;
}

static void vk_surf0_store(uint32_t tex_va, uint32_t surf_va) {
    if (!tex_va || !surf_va) return;
    pthread_mutex_lock(&g_vk_surf_mtx);
    uint32_t slot = (tex_va >> 5) & (DW8_VK_SURF0_CAP - 1u);
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t idx = (slot + i) & (DW8_VK_SURF0_CAP - 1u);
        if (g_vk_surf0[idx].tex_va == 0u || g_vk_surf0[idx].tex_va == tex_va) {
            g_vk_surf0[idx].tex_va = tex_va;
            g_vk_surf0[idx].surf_va = surf_va;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_surf_mtx);
}

static __attribute__((unused)) uint32_t vk_resolve_surface_id(uint32_t surf_va, int is_ds) {
    if (surf_va == 0u) return 0xFFFFFFFFu; /* explicit D3D9 NULL unbind */
    if (!is_ds && surf_va == g_vk_backbuf_surf_va) return 0u;
    if (is_ds && surf_va == g_vk_def_ds_surf_va) return 0u;
    if (is_valid_guest_com_va_c(surf_va) &&
        g_vtbl_surface != 0u &&
        rd32(surf_va + 0x00u) == g_vtbl_surface) {
        dw8_subres_parent_entry_t sp;
        if (d3d9_subres_parent_get(surf_va, &sp) && is_valid_guest_com_va_c(sp.parent_va)) {
            return sp.parent_va;
        }
        uint32_t parent = rd32(surf_va + 0x1Cu);
        if (is_valid_guest_com_va_c(parent)) return parent;
    }
    return surf_va;
}

static uint32_t g_d3d9_active_bb_w = 0u;
static uint32_t g_d3d9_active_bb_h = 0u;

static void d3d9_get_active_bb_dims(uint32_t dev_va, uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 0u, h = 0u;
    if (dev_va != 0u && is_valid_guest_com_va_c(dev_va) &&
        g_vtbl_device != 0u && rd32(dev_va + 0x00u) == g_vtbl_device) {
        w = rd32(dev_va + 0x0Cu);
        h = rd32(dev_va + 0x10u);
    }
    if ((w == 0u || h == 0u) && g_d3d9_active_bb_w > 0u && g_d3d9_active_bb_h > 0u) {
        w = g_d3d9_active_bb_w;
        h = g_d3d9_active_bb_h;
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if ((w == 0u || h == 0u) && g_active_dev_va != 0u && is_valid_guest_com_va_c(g_active_dev_va)) {
        w = rd32(g_active_dev_va + 0x0Cu);
        h = rd32(g_active_dev_va + 0x10u);
    }
#endif
    if ((w == 0u || h == 0u) && g_vk_backbuf_surf_va != 0u && is_valid_guest_com_va_c(g_vk_backbuf_surf_va)) {
        w = rd32(g_vk_backbuf_surf_va + 0x0Cu);
        h = rd32(g_vk_backbuf_surf_va + 0x10u);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if ((w == 0u || h == 0u) && dw8_vk_active_fast()) {
        dw8_vk_telemetry_t tel;
        memset(&tel, 0, sizeof(tel));
        if (dw8_vk_get_frame_telemetry(&tel) && tel.out_width > 0u && tel.out_height > 0u) {
            w = tel.out_width;
            h = tel.out_height;
        }
    }
#endif
    if (w == 0u || h == 0u) {
        const char *ew = getenv("DW8_VK_OUT_W");
        const char *eh = getenv("DW8_VK_OUT_H");
        long vw = (ew && ew[0]) ? strtol(ew, NULL, 0) : 0L;
        long vh = (eh && eh[0]) ? strtol(eh, NULL, 0) : 0L;
        uint32_t req_w = (vw > 0L) ? (uint32_t)vw : 3040u;
        uint32_t req_h = (vh > 0L) ? (uint32_t)vh : 1904u;
        if (req_w != 3040u || req_h != 1904u) {
            const char *ora = getenv("DW8_DXVK_ORACLE_1200P");
            const char *val = getenv("DW8_VK_VALIDATION");
            const char *custom = getenv("DW8_VK_ALLOW_CUSTOM_RES");
            int allow_ora = (ora && ora[0] && strcmp(ora, "0") != 0) &&
                            (req_w == 1920u && req_h == 1200u);
            int allow_vvl = (val && val[0] && strcmp(val, "0") != 0);
            int allow_custom = (custom && custom[0] && strcmp(custom, "0") != 0);
            if (!allow_ora && !allow_vvl && !allow_custom) {
                req_w = 3040u;
                req_h = 1904u;
            }
        }
        w = req_w;
        h = req_h;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static void vk_reset_surface_singletons(uint32_t w, uint32_t h, uint32_t fmt, uint32_t dsfmt) {
    uint32_t def_w = 0u, def_h = 0u;
    d3d9_get_active_bb_dims(0u, &def_w, &def_h);
    uint32_t eff_w = w ? w : def_w;
    uint32_t eff_h = h ? h : def_h;
    uint32_t stale_surfs[DW8_VK_SURF0_CAP];
    uint32_t stale_cnt = 0u;
    pthread_mutex_lock(&g_vk_surf_mtx);
    for (uint32_t i = 0u; i < DW8_VK_SURF0_CAP; ++i) {
        if (g_vk_surf0[i].surf_va != 0u) {
            stale_surfs[stale_cnt++] = g_vk_surf0[i].surf_va;
        }
    }
    memset(g_vk_surf0, 0, sizeof(g_vk_surf0));
    pthread_mutex_unlock(&g_vk_surf_mtx);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    for (uint32_t i = 0u; i < stale_cnt; ++i) {
        d3d_com_release_va(stale_surfs[i]);
    }
#else
    (void)stale_surfs; (void)stale_cnt;
#endif
    g_vk_backbuf_surf_va = alloc_d3d_res(get_surface_vtbl(), 0, eff_w, eff_h, fmt ? fmt : 21u);
    wr32(g_vk_backbuf_surf_va + 0x18u, 1024u); /* immortal singleton */
    g_vk_def_ds_surf_va  = alloc_d3d_res(get_surface_vtbl(), 0, eff_w, eff_h, dsfmt ? dsfmt : 75u);
    wr32(g_vk_def_ds_surf_va + 0x18u, 1024u);
    g_vk_cur_rt_surf[0] = g_vk_backbuf_surf_va;
    g_vk_cur_rt_surf[1] = 0u;
    g_vk_cur_rt_surf[2] = 0u;
    g_vk_cur_rt_surf[3] = 0u;
    g_vk_cur_ds_surf    = g_vk_def_ds_surf_va;
}

static void d3d9_mip_lock_scrub_obj(uint32_t obj_va);
static void d3d9_tex_levels_scrub(uint32_t obj_va);
static void d3d9_glyph_tag_scrub(uint32_t tex_va);

void dw8_d3d9_recycle_guest_obj(uint32_t guest_va) {
    if (!guest_va) return;
    if (guest_va == g_vk_backbuf_surf_va || guest_va == g_vk_def_ds_surf_va) return;
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (guest_va == g_active_d3d9_va || guest_va == g_active_dev_va) return;
#endif
    uint32_t vtbl = is_valid_guest_com_va_c(guest_va) ? rd32(guest_va + 0x00u) : 0u;
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    if (vtbl != 0u && g_vtbl_stateblock != 0u && vtbl == g_vtbl_stateblock) {
        vk_sb_release_slot(rd32(guest_va + 0x1Cu));
    }
#endif
    int is_container_tex = (vtbl != 0u &&
                            (vtbl == g_vtbl_texture || vtbl == g_vtbl_cubetex || vtbl == g_vtbl_voltex));
    d3d9_subres_parent_scrub(guest_va, is_container_tex);
    vk_surf0_on_recycle(guest_va);
    d3d9_mip_lock_scrub_obj(guest_va);
    d3d9_tex_levels_scrub(guest_va);
    d3d9_glyph_tag_scrub(guest_va);
    uint32_t data_va = rd32(guest_va + 0x04u);
    if (data_va) {
        dw8_heap_free(data_va);
        wr32(guest_va + 0x04u, 0u);
        wr32(guest_va + 0x08u, 0u);
    }
    wr32(guest_va + 0x1Cu, 0xFFFFFFFFu);
    d3d9_sc_scrub_destroyed_obj(guest_va);
    pthread_mutex_lock(&g_com_fl_mtx);
    if (g_com_freelist_cnt < DW8_COM_FREELIST_CAP) {
        g_com_freelist[g_com_freelist_cnt++] = guest_va;
    }
    pthread_mutex_unlock(&g_com_fl_mtx);
}

/* ============================================================================
 * Retroid Pocket 6 dynamic button glyph texture replacement cache
 * ============================================================================ */
#define DW8_RP6_TEX_CACHE_CAP DW8_UI_GLYPH_CACHE_CAP

typedef struct {
    int      layout;
    uint32_t btn;
    uint32_t width;
    uint32_t height;
    uint32_t tex_va;
} dw8_rp6_tex_entry_t;

static pthread_mutex_t     g_rp6_tex_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_rp6_tex_entry_t g_rp6_tex_cache[DW8_RP6_TEX_CACHE_CAP];
static uint32_t            g_rp6_tex_cnt = 0;
static uint32_t            g_rp6_tex_dev_va = 0;

static inline int is_valid_guest_com_va_c(uint32_t va) {
    if (__builtin_expect((va & 15u) != 0u, 0)) return 0;
    if (__builtin_expect(va >= DW8_COM_ARENA_BASE && va + 32u <= DW8_COM_ARENA_END, 1)) return 1;
    return (va >= DW8_HEAP_BASE && va + 32u <= DW8_HEAP_END);
}

static void rp6_glyph_release_one(uint32_t tex_va) {
    if (!tex_va) return;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        dw8_dxvk_release(tex_va);
        return;
    }
#endif
    dw8_d3d9_recycle_guest_obj(tex_va);
}

static void rp6_glyph_release_cache(void) {
    uint32_t vas[DW8_RP6_TEX_CACHE_CAP];
    uint32_t cnt = 0;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    cnt = g_rp6_tex_cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        vas[i] = g_rp6_tex_cache[i].tex_va;
    }
    g_rp6_tex_cnt = 0;
    g_rp6_tex_dev_va = 0;
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    for (uint32_t i = 0; i < cnt; ++i) {
        rp6_glyph_release_one(vas[i]);
    }
}

static uint32_t rp6_glyph_get_or_create_tex(uint32_t dev_va, uint32_t orig_tex_va, int spr) {
    int layout = DW8_GLYPH_LAYOUT_RETRO;
    dw8_rp6_btn_id_t btn = dw8_rp6_resolve_sprite_btn(spr, &layout);
    if (btn <= DW8_RP6_BTN_NONE || btn >= DW8_RP6_BTN_COUNT ||
        layout < 0 || layout == DW8_UI_GLYPH_LAYOUT_ORIG || layout >= DW8_UI_GLYPH_LAYOUT_COUNT) {
        return orig_tex_va;
    }
    uint32_t w = rd32(orig_tex_va + 0x0Cu);
    uint32_t h = rd32(orig_tex_va + 0x10u);
    if (w == 0u || h == 0u || w > 128u || h > 64u) {
        return orig_tex_va;
    }

    uint32_t stale_vas[DW8_RP6_TEX_CACHE_CAP];
    uint32_t stale_cnt = 0;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    if (g_rp6_tex_dev_va != dev_va) {
        stale_cnt = g_rp6_tex_cnt;
        for (uint32_t i = 0; i < stale_cnt; ++i) stale_vas[i] = g_rp6_tex_cache[i].tex_va;
        g_rp6_tex_cnt = 0;
        g_rp6_tex_dev_va = dev_va;
    }
    for (uint32_t i = 0; i < g_rp6_tex_cnt; ++i) {
        if (g_rp6_tex_cache[i].layout == layout &&
            g_rp6_tex_cache[i].btn    == (uint32_t)btn &&
            g_rp6_tex_cache[i].width  == w &&
            g_rp6_tex_cache[i].height == h) {
            uint32_t found = g_rp6_tex_cache[i].tex_va;
            pthread_mutex_unlock(&g_rp6_tex_mtx);
            for (uint32_t j = 0; j < stale_cnt; ++j) rp6_glyph_release_one(stale_vas[j]);
            return found;
        }
    }
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    for (uint32_t j = 0; j < stale_cnt; ++j) rp6_glyph_release_one(stale_vas[j]);

    uint8_t px[128u * 64u * 4u];
    dw8_rp6_render_glyph_bgra(btn, layout, w, h, px);

    uint32_t new_tex = 0;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t hr = dw8_dxvk_dev_create_texture(dev_va, w, h, 1u, 0u, 21u, 1u, &new_tex);
        if (hr != DW8_S_OK || !new_tex) return orig_tex_va;
        hr = dw8_dxvk_tex_upload_bgra_top_down(new_tex, px, w, h, w * 4u);
        if (hr != DW8_S_OK) {
            dw8_dxvk_release(new_tex);
            return orig_tex_va;
        }
    } else
#endif
    {
        new_tex = alloc_d3d_res(get_texture_vtbl(), w * h * 4u, w, h, 21u);
        uint32_t buf = rd32(new_tex + 0x04u);
        if (buf) memcpy(DW8_PTR(buf), px, (size_t)w * h * 4u);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast()) {
            dw8_vk_create_texture(new_tex, w, h, 1u, 0u, 21u, 1u);
            dw8_vk_upload_texture_level(new_tex, 0u, px, w * 4u, w, h, 21u);
        }
#endif
    }

    uint32_t release_dup = 0;
    uint32_t result = new_tex;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    if (g_rp6_tex_dev_va != dev_va) {
        release_dup = new_tex;
        result = orig_tex_va;
    } else {
        uint32_t existing = 0;
        for (uint32_t i = 0; i < g_rp6_tex_cnt; ++i) {
            if (g_rp6_tex_cache[i].layout == layout &&
                g_rp6_tex_cache[i].btn    == (uint32_t)btn &&
                g_rp6_tex_cache[i].width  == w &&
                g_rp6_tex_cache[i].height == h) {
                existing = g_rp6_tex_cache[i].tex_va;
                break;
            }
        }
        if (existing) {
            release_dup = new_tex;
            result = existing;
        } else if (g_rp6_tex_cnt < DW8_RP6_TEX_CACHE_CAP) {
            g_rp6_tex_cache[g_rp6_tex_cnt++] = (dw8_rp6_tex_entry_t){
                layout, (uint32_t)btn, w, h, new_tex
            };
        } else {
            release_dup = new_tex;
            result = orig_tex_va;
        }
    }
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    if (release_dup) rp6_glyph_release_one(release_dup);
    return result;
}

/* ============================================================================
 * IDirect3DSurface9 (17 vtable slots)
 * ============================================================================ */
static void surf_GetDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t desc = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_surf_get_desc(self, desc));
        return;
    }
#endif
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14)); /* Format */
        wr32(desc + 4,  1u);                /* D3DRTYPE_SURFACE */
        wr32(desc + 24, rd32(self + 0x0C)); /* Width */
        wr32(desc + 28, rd32(self + 0x10)); /* Height */
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static inline uint32_t d3d9_mip_dim(uint32_t base, uint32_t level) {
    uint32_t v = base ? base : 1u;
    if (level >= 31u) return 1u;
    v >>= level;
    return v ? v : 1u;
}

static uint32_t d3d9_calc_exact_slice_bytes(uint32_t fmt, uint32_t uw, uint32_t uh, uint32_t *out_pitch) {
    uint32_t w = uw ? uw : 1u;
    uint32_t h = uh ? uh : 1u;
    uint32_t pitch = dw8_d3d9_fmt_row_pitch(fmt, w);
    if (out_pitch) *out_pitch = pitch;
    uint64_t bytes = dw8_d3d9_fmt_slice_pitch(fmt, w, h);
    if (bytes > 64ull * 1024ull * 1024ull) bytes = 64ull * 1024ull * 1024ull;
    return (uint32_t)bytes;
}

static uint32_t d3d9_apply_rect_offset(uint32_t buf, uint32_t alloc_sz, uint32_t fmt,
                                       uint32_t mw, uint32_t mh, uint32_t row_pitch,
                                       uint32_t rect_va) {
    if (!buf || !rect_va) return buf;
    int32_t left_i = (int32_t)rd32(rect_va + 0u);
    int32_t top_i  = (int32_t)rd32(rect_va + 4u);
    uint32_t left  = (left_i > 0) ? (uint32_t)left_i : 0u;
    uint32_t top   = (top_i  > 0) ? (uint32_t)top_i  : 0u;
    if (mw > 0u && left >= mw) left = mw - 1u;
    if (mh > 0u && top  >= mh) top  = mh - 1u;
    uint64_t off = dw8_d3d9_fmt_byte_offset(fmt, left, top, 0u, row_pitch, 0u);
    if (off >= (uint64_t)alloc_sz) return buf;
    return buf + (uint32_t)off;
}

static uint32_t d3d9_apply_box_offset(uint32_t buf, uint32_t alloc_sz, uint32_t fmt,
                                      uint32_t mw, uint32_t mh, uint32_t md,
                                      uint32_t row_pitch, uint32_t slice_pitch,
                                      uint32_t box_va) {
    if (!buf || !box_va) return buf;
    int32_t left_i  = (int32_t)rd32(box_va + 0u);
    int32_t top_i   = (int32_t)rd32(box_va + 4u);
    int32_t front_i = (int32_t)rd32(box_va + 16u);
    uint32_t left   = (left_i  > 0) ? (uint32_t)left_i  : 0u;
    uint32_t top    = (top_i   > 0) ? (uint32_t)top_i   : 0u;
    uint32_t slice  = (front_i > 0) ? (uint32_t)front_i : 0u;
    if (mw > 0u && left  >= mw) left  = mw - 1u;
    if (mh > 0u && top   >= mh) top   = mh - 1u;
    if (md > 0u && slice >= md) slice = md - 1u;
    uint64_t off = dw8_d3d9_fmt_byte_offset(fmt, left, top, slice, row_pitch, slice_pitch);
    if (off >= (uint64_t)alloc_sz) return buf;
    return buf + (uint32_t)off;
}

static uint32_t d3d9_calc_safe_lock_bytes(uint32_t fmt, uint32_t uw, uint32_t uh, uint32_t *out_pitch) {
    uint32_t pitch = 0u;
    uint32_t tight = d3d9_calc_exact_slice_bytes(fmt, uw, uh, &pitch);
    if (out_pitch) *out_pitch = pitch;
    /* Koei's DXT fallback loop (L_004DDCBA / L_004DE001) triggers when uw < 4 on DXT
     * and advances by pitch * uh rows; ensure buffer comfortably covers that span. */
    if (uw < 4u) {
        uint64_t strided = (uint64_t)pitch * (uint64_t)(uh ? uh : 1u);
        if (strided <= 64ull * 1024ull * 1024ull && (uint32_t)strided > tight) {
            tight = (uint32_t)strided;
        }
    }
    if (tight < 64u) tight = 64u;
    return tight + 64u;
}

static uint32_t d3d9_calc_full_mips(uint32_t w, uint32_t h) {
    uint32_t dim = (w > h) ? w : h;
    uint32_t m = 1u;
    while (dim > 1u) {
        dim >>= 1;
        m++;
    }
    return m;
}

#define DW8_D3D9_TEX_LEVELS_CAP 8192u
typedef struct {
    uint32_t tex_va;
    uint32_t levels;
} dw8_d3d9_tex_levels_t;

static pthread_mutex_t       g_tex_levels_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_d3d9_tex_levels_t g_tex_levels[DW8_D3D9_TEX_LEVELS_CAP];

static void d3d9_tex_levels_set(uint32_t tex_va, uint32_t levels) {
    if (!tex_va) return;
    uint32_t slot = (tex_va >> 5) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
    pthread_mutex_lock(&g_tex_levels_mtx);
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t idx = (slot + i) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
        if (g_tex_levels[idx].tex_va == 0u || g_tex_levels[idx].tex_va == tex_va) {
            g_tex_levels[idx].tex_va = tex_va;
            g_tex_levels[idx].levels = levels ? levels : 1u;
            break;
        }
    }
    pthread_mutex_unlock(&g_tex_levels_mtx);
}

static uint32_t d3d9_tex_levels_get(uint32_t tex_va) {
    if (!tex_va) return 1u;
    uint32_t res = 1u;
    uint32_t slot = (tex_va >> 5) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
    pthread_mutex_lock(&g_tex_levels_mtx);
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t idx = (slot + i) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
        if (g_tex_levels[idx].tex_va == tex_va) {
            res = g_tex_levels[idx].levels ? g_tex_levels[idx].levels : 1u;
            break;
        }
    }
    pthread_mutex_unlock(&g_tex_levels_mtx);
    return res;
}

static void d3d9_tex_levels_scrub(uint32_t obj_va) {
    if (!obj_va) return;
    uint32_t slot = (obj_va >> 5) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
    pthread_mutex_lock(&g_tex_levels_mtx);
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t idx = (slot + i) & (DW8_D3D9_TEX_LEVELS_CAP - 1u);
        if (g_tex_levels[idx].tex_va == obj_va) {
            g_tex_levels[idx].tex_va = 0u;
            g_tex_levels[idx].levels = 0u;
            break;
        }
    }
    pthread_mutex_unlock(&g_tex_levels_mtx);
}

/* ============================================================================
 * 4-tier O(1) lock-free Pack-7 glyph tag side-table (WP-A1 / GAP-P0-01)
 * Keeps guest 32-byte COM header +0x1C free of glyph tag collisions.
 * ============================================================================ */
#define DW8_COM_GLYPH_LUT_LEN    ((DW8_COM_ARENA_END - DW8_COM_ARENA_BASE) >> 4) /* 425,984 B = 416 KiB BSS */
#define DW8_GLYPH_SPR_MIN        114
#define DW8_GLYPH_SPR_MAX        160
#define DW8_GLYPH_SPR_BIAS       113 /* spr 114..160 -> tag 1..47 (48 reserved; 0 = untagged) */

#define DW8_GLYPH_OVF_CAP        1024u
#define DW8_GLYPH_OVF_MAX_PROBE  64u
#define DW8_GLYPH_OVF_EMPTY      0u
#define DW8_GLYPH_OVF_TOMBSTONE  0xFFFFFFFFu

_Static_assert(((DW8_COM_ARENA_END - DW8_COM_ARENA_BASE) & 15u) == 0u,
               "COM arena size must be 16-byte aligned");
_Static_assert((DW8_GLYPH_OVF_CAP & (DW8_GLYPH_OVF_CAP - 1u)) == 0u,
               "DW8_GLYPH_OVF_CAP must be a power of two");
_Static_assert((DW8_GLYPH_SPR_MAX - DW8_GLYPH_SPR_BIAS) <= 48,
               "Pack-7 glyph tag must fit inside 1..48");

typedef struct {
    uint32_t tex_va; /* 0 = EMPTY, 0xFFFFFFFFu = TOMBSTONE, else guest VA >= DW8_COM_ARENA_END */
    int32_t  spr;    /* -1 when empty/tombstone, else 114..160 */
} dw8_glyph_ovf_entry_t;

static uint32_t              g_glyph_tagged_count    = 0u;
static uint32_t              g_glyph_overflow_count  = 0u;
static uint8_t               g_com_glyph_lut[DW8_COM_GLYPH_LUT_LEN];
static pthread_mutex_t       g_glyph_ovf_mtx         = PTHREAD_MUTEX_INITIALIZER;
static dw8_glyph_ovf_entry_t g_glyph_overflow[DW8_GLYPH_OVF_CAP];
static int                   g_glyph_ovf_full_warned = 0;

static int (*g_d3d9_test_glyph_id_cb)(uint32_t w, uint32_t h, uint32_t pitch, const void *bgra) = NULL;

static inline int d3d9_glyph_in_com_arena(uint32_t tex_va) {
    return (tex_va >= DW8_COM_ARENA_BASE &&
            tex_va <  DW8_COM_ARENA_END  &&
            (tex_va & 15u) == 0u);
}

static inline uint32_t d3d9_glyph_ovf_slot(uint32_t tex_va) {
    return ((tex_va >> 4) * 2654435761u) >> 22; /* 32 - log2(1024) = 22 */
}

static int32_t d3d9_glyph_tag_get(uint32_t tex_va) {
    if (__builtin_expect(tex_va == 0u, 0)) return -1;
    /* L1: zero-cost early exit when no texture is tagged anywhere */
    if (__builtin_expect(__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) == 0u, 1)) {
        return -1;
    }
    /* L3: O(1) lock-free direct-mapped LUT for COM arena (6.5 MiB / 16 B = 416 KiB) */
    if (__builtin_expect(d3d9_glyph_in_com_arena(tex_va), 1)) {
        uint32_t idx = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        uint8_t  tag = __atomic_load_n(&g_com_glyph_lut[idx], __ATOMIC_ACQUIRE);
        return (tag != 0u) ? ((int32_t)tag + DW8_GLYPH_SPR_BIAS) : -1;
    }
    /* L4: heap overflow fallback (tex_va >= DW8_COM_ARENA_END), bounded 64-probe tombstone table */
    if (tex_va < DW8_COM_ARENA_END) return -1;
    if (__builtin_expect(__atomic_load_n(&g_glyph_overflow_count, __ATOMIC_ACQUIRE) == 0u, 1)) {
        return -1;
    }
    int32_t  res   = -1;
    uint32_t start = d3d9_glyph_ovf_slot(tex_va);
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == DW8_GLYPH_OVF_EMPTY) break;          /* probe chain ends; guaranteed absent */
        if (va == DW8_GLYPH_OVF_TOMBSTONE) continue;   /* keep probing past deleted slot */
        if (va == tex_va) {
            res = g_glyph_overflow[idx].spr;
            break;
        }
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
    return res;
}

static void d3d9_glyph_tag_scrub(uint32_t tex_va) {
    if (tex_va == 0u) return;
    if (__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) == 0u) return;

    if (d3d9_glyph_in_com_arena(tex_va)) {
        uint32_t idx = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        /* Avoid cache-line write-for-ownership when recycling untagged COM objects */
        if (__atomic_load_n(&g_com_glyph_lut[idx], __ATOMIC_RELAXED) == 0u) return;
        uint8_t prev = __atomic_exchange_n(&g_com_glyph_lut[idx], 0u, __ATOMIC_ACQ_REL);
        if (prev != 0u) {
            __atomic_fetch_sub(&g_glyph_tagged_count, 1u, __ATOMIC_RELAXED);
        }
        return;
    }
    if (tex_va < DW8_COM_ARENA_END) return;
    if (__atomic_load_n(&g_glyph_overflow_count, __ATOMIC_ACQUIRE) == 0u) return;

    uint32_t start = d3d9_glyph_ovf_slot(tex_va);
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == DW8_GLYPH_OVF_EMPTY) break;
        if (va == tex_va) {
            g_glyph_overflow[idx].tex_va = DW8_GLYPH_OVF_TOMBSTONE;
            g_glyph_overflow[idx].spr    = -1;
            __atomic_fetch_sub(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
            break;
        }
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}

static void d3d9_glyph_tag_set(uint32_t tex_va, int32_t spr) {
    if (tex_va == 0u) return;
    if (spr < DW8_GLYPH_SPR_MIN || spr > DW8_GLYPH_SPR_MAX) {
        d3d9_glyph_tag_scrub(tex_va);
        return;
    }
    if (d3d9_glyph_in_com_arena(tex_va)) {
        uint32_t idx  = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        uint8_t  tag  = (uint8_t)(spr - DW8_GLYPH_SPR_BIAS);
        uint8_t  prev = __atomic_exchange_n(&g_com_glyph_lut[idx], tag, __ATOMIC_ACQ_REL);
        if (prev == 0u) {
            __atomic_fetch_add(&g_glyph_tagged_count, 1u, __ATOMIC_RELAXED);
        }
        return;
    }
    if (tex_va < DW8_COM_ARENA_END) return;

    uint32_t start      = d3d9_glyph_ovf_slot(tex_va);
    uint32_t first_tomb = DW8_GLYPH_OVF_CAP;
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == tex_va) {
            g_glyph_overflow[idx].spr = spr;
            pthread_mutex_unlock(&g_glyph_ovf_mtx);
            return;
        }
        if (va == DW8_GLYPH_OVF_TOMBSTONE) {
            if (first_tomb == DW8_GLYPH_OVF_CAP) first_tomb = idx;
            continue;
        }
        if (va == DW8_GLYPH_OVF_EMPTY) {
            uint32_t ins = (first_tomb != DW8_GLYPH_OVF_CAP) ? first_tomb : idx;
            g_glyph_overflow[ins].tex_va = tex_va;
            g_glyph_overflow[ins].spr    = spr;
            __atomic_fetch_add(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_glyph_ovf_mtx);
            return;
        }
    }
    /* Probe window exhausted: reuse first tombstone if found, otherwise warn once (NO full scan) */
    if (first_tomb != DW8_GLYPH_OVF_CAP) {
        g_glyph_overflow[first_tomb].tex_va = tex_va;
        g_glyph_overflow[first_tomb].spr    = spr;
        __atomic_fetch_add(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
    } else if (!g_glyph_ovf_full_warned) {
        g_glyph_ovf_full_warned = 1;
        fprintf(stderr,
                "[d3d9] WARN: g_glyph_overflow[%u] probe window (%u) full; leaving tex=0x%08X untagged\n",
                DW8_GLYPH_OVF_CAP, DW8_GLYPH_OVF_MAX_PROBE, tex_va);
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}

/* Single-threaded D3D9 shutdown only (do NOT call from dev_Reset). */
static void d3d9_glyph_tag_clear_all(void) {
    for (uint32_t i = 0u; i < DW8_COM_GLYPH_LUT_LEN; ++i) {
        __atomic_store_n(&g_com_glyph_lut[i], 0u, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    memset(g_glyph_overflow, 0, sizeof(g_glyph_overflow));
    g_glyph_ovf_full_warned = 0;
    __atomic_store_n(&g_glyph_overflow_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_glyph_tagged_count,   0u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}

/* Test/observability accessors for host_pc/smoke_test.c (WP-A1) */
uint32_t dw8_d3d9_get_glyph_tagged_count(void) {
    return __atomic_load_n(&g_glyph_tagged_count, __ATOMIC_ACQUIRE);
}
uint32_t dw8_d3d9_get_glyph_overflow_count(void) {
    return __atomic_load_n(&g_glyph_overflow_count, __ATOMIC_ACQUIRE);
}
uint64_t dw8_d3d9_get_state_cache_epoch(void) {
    uint64_t ep;
    pthread_mutex_lock(&g_sc_mtx);
    ep = g_sc.epoch;
    pthread_mutex_unlock(&g_sc_mtx);
    return ep;
}
int32_t dw8_d3d9_test_glyph_tag_get(uint32_t tex_va) {
    return d3d9_glyph_tag_get(tex_va);
}
void dw8_d3d9_test_glyph_tag_set(uint32_t tex_va, int32_t spr) {
    d3d9_glyph_tag_set(tex_va, spr);
}
void dw8_d3d9_test_glyph_tag_scrub(uint32_t tex_va) {
    d3d9_glyph_tag_scrub(tex_va);
}
uint32_t dw8_d3d9_test_glyph_ovf_slot(uint32_t tex_va) {
    return d3d9_glyph_ovf_slot(tex_va);
}
uint32_t dw8_d3d9_test_glyph_ovf_raw_va(uint32_t slot) {
    uint32_t va = 0u;
    if (slot < DW8_GLYPH_OVF_CAP) {
        pthread_mutex_lock(&g_glyph_ovf_mtx);
        va = g_glyph_overflow[slot].tex_va;
        pthread_mutex_unlock(&g_glyph_ovf_mtx);
    }
    return va;
}
int dw8_d3d9_test_glyph_ovf_warned(void) {
    int w;
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    w = g_glyph_ovf_full_warned;
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
    return w;
}
void dw8_d3d9_test_glyph_tag_clear_all(void) {
    d3d9_glyph_tag_clear_all();
}
void dw8_d3d9_test_set_glyph_id_cb(int (*cb)(uint32_t, uint32_t, uint32_t, const void *)) {
    g_d3d9_test_glyph_id_cb = cb;
}
uint32_t dw8_d3d9_test_get_subres_parent_count(void) {
    return __atomic_load_n(&g_subres_parent_live, __ATOMIC_ACQUIRE);
}
int dw8_d3d9_test_lookup_subres_parent(uint32_t subres_va, uint32_t *out_parent_va,
                                       uint32_t *out_face, uint32_t *out_level,
                                       uint32_t *out_rtype) {
    dw8_subres_parent_entry_t e;
    if (!d3d9_subres_parent_get(subres_va, &e)) return 0;
    if (out_parent_va) *out_parent_va = e.parent_va;
    if (out_face)      *out_face      = e.face;
    if (out_level)     *out_level     = e.level;
    if (out_rtype)     *out_rtype     = e.rtype;
    return 1;
}

#define DW8_D3D9_MIP_LOCK_CAP 128u
typedef struct {
    uint32_t obj_va;
    uint32_t subres;
    uint32_t buf_va;
    uint32_t alloc_bytes;
} dw8_d3d9_mip_lock_t;

static pthread_mutex_t     g_mip_lock_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_d3d9_mip_lock_t g_mip_locks[DW8_D3D9_MIP_LOCK_CAP];

static uint32_t d3d9_mip_lock_acquire(uint32_t obj_va, uint32_t subres, uint32_t bytes) {
    uint32_t old_buf = 0u;
    pthread_mutex_lock(&g_mip_lock_mtx);
    int free_idx = -1;
    for (uint32_t i = 0; i < DW8_D3D9_MIP_LOCK_CAP; ++i) {
        if (g_mip_locks[i].obj_va == obj_va && g_mip_locks[i].subres == subres) {
            old_buf = g_mip_locks[i].buf_va;
            g_mip_locks[i].buf_va = 0u;
            g_mip_locks[i].alloc_bytes = 0u;
            free_idx = (int)i;
            break;
        }
        if (free_idx < 0 && g_mip_locks[i].obj_va == 0u) free_idx = (int)i;
    }
    pthread_mutex_unlock(&g_mip_lock_mtx);
    if (old_buf) dw8_heap_free(old_buf);
    uint32_t eff_bytes = bytes ? bytes : 64u;
    uint32_t buf = dw8_heap_alloc(eff_bytes, 1);
    if (!buf) return 0u;
    pthread_mutex_lock(&g_mip_lock_mtx);
    if (free_idx >= 0 && g_mip_locks[free_idx].obj_va == 0u) {
        g_mip_locks[free_idx].obj_va = obj_va;
        g_mip_locks[free_idx].subres = subres;
        g_mip_locks[free_idx].buf_va = buf;
        g_mip_locks[free_idx].alloc_bytes = eff_bytes;
    } else if (free_idx >= 0 && g_mip_locks[free_idx].obj_va == obj_va && g_mip_locks[free_idx].subres == subres) {
        g_mip_locks[free_idx].buf_va = buf;
        g_mip_locks[free_idx].alloc_bytes = eff_bytes;
    } else {
        for (uint32_t i = 0; i < DW8_D3D9_MIP_LOCK_CAP; ++i) {
            if (g_mip_locks[i].obj_va == 0u) {
                g_mip_locks[i].obj_va = obj_va;
                g_mip_locks[i].subres = subres;
                g_mip_locks[i].buf_va = buf;
                g_mip_locks[i].alloc_bytes = eff_bytes;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mip_lock_mtx);
    return buf;
}

static uint32_t d3d9_mip_lock_peek(uint32_t obj_va, uint32_t subres, uint32_t *out_bytes) {
    uint32_t buf = 0u;
    uint32_t sz = 0u;
    pthread_mutex_lock(&g_mip_lock_mtx);
    for (uint32_t i = 0; i < DW8_D3D9_MIP_LOCK_CAP; ++i) {
        if (g_mip_locks[i].obj_va == obj_va && g_mip_locks[i].subres == subres) {
            buf = g_mip_locks[i].buf_va;
            sz = g_mip_locks[i].alloc_bytes;
            break;
        }
    }
    pthread_mutex_unlock(&g_mip_lock_mtx);
    if (out_bytes) *out_bytes = sz;
    return buf;
}

static void d3d9_mip_lock_release(uint32_t obj_va, uint32_t subres) {
    uint32_t buf = 0u;
    pthread_mutex_lock(&g_mip_lock_mtx);
    for (uint32_t i = 0; i < DW8_D3D9_MIP_LOCK_CAP; ++i) {
        if (g_mip_locks[i].obj_va == obj_va && g_mip_locks[i].subres == subres) {
            buf = g_mip_locks[i].buf_va;
            g_mip_locks[i].obj_va = 0u;
            g_mip_locks[i].subres = 0u;
            g_mip_locks[i].buf_va = 0u;
            g_mip_locks[i].alloc_bytes = 0u;
            break;
        }
    }
    pthread_mutex_unlock(&g_mip_lock_mtx);
    if (buf) dw8_heap_free(buf);
}

static void d3d9_mip_lock_scrub_obj(uint32_t obj_va) {
    uint32_t to_free[16];
    uint32_t n = 0u;
    pthread_mutex_lock(&g_mip_lock_mtx);
    for (uint32_t i = 0; i < DW8_D3D9_MIP_LOCK_CAP; ++i) {
        if (g_mip_locks[i].obj_va == obj_va) {
            if (g_mip_locks[i].buf_va && n < 16u) to_free[n++] = g_mip_locks[i].buf_va;
            g_mip_locks[i].obj_va = 0u;
            g_mip_locks[i].subres = 0u;
            g_mip_locks[i].buf_va = 0u;
            g_mip_locks[i].alloc_bytes = 0u;
        }
    }
    pthread_mutex_unlock(&g_mip_lock_mtx);
    for (uint32_t i = 0; i < n; ++i) dw8_heap_free(to_free[i]);
}

static void surf_LockRect(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t lr    = DW8_ARG(c, 1);
    uint32_t rect  = DW8_ARG(c, 2);
    uint32_t flags = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_surf_lock_rect(self, lr, rect, flags));
        return;
    }
#endif
    (void)flags;
    uint32_t w   = rd32(self + 0x0C);
    uint32_t h   = rd32(self + 0x10);
    uint32_t fmt = rd32(self + 0x14);
    uint32_t pitch = 0u;
    uint32_t sz = d3d9_calc_safe_lock_bytes(fmt ? fmt : 21u, w ? w : 64u, h ? h : 64u, &pitch);
    uint32_t buf = rd32(self + 0x04);
    uint32_t old_sz = rd32(self + 0x08);
    if (!buf || old_sz < sz) {
        if (buf) dw8_heap_free(buf);
        buf = dw8_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    uint32_t pbits = d3d9_apply_rect_offset(buf, sz, fmt ? fmt : 21u, w ? w : 64u, h ? h : 64u, pitch, rect);
    if (lr) {
        wr32(lr + 0, pitch); /* Pitch */
        wr32(lr + 4, pbits); /* pBits */
    }
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void surf_UnlockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_surf_unlock_rect(self));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self)) {
        uint32_t buf = rd32(self + 0x04u);
        uint32_t bsz = rd32(self + 0x08u);
        uint32_t w   = rd32(self + 0x0Cu);
        uint32_t h   = rd32(self + 0x10u);
        uint32_t fmt = rd32(self + 0x14u);
        uint32_t eff_fmt = fmt ? fmt : 21u;
        uint32_t pitch = 0u;
        uint32_t need  = d3d9_calc_exact_slice_bytes(eff_fmt, w, h, &pitch);
        dw8_subres_parent_entry_t sp;
        if (buf != 0u && w > 0u && h > 0u && need <= bsz && d3d9_subres_parent_get(self, &sp) &&
            is_valid_guest_com_va_c(sp.parent_va)) {
            if (sp.rtype == 5u /* D3DRTYPE_CUBETEXTURE */) {
                dw8_vk_upload_cube_face(sp.parent_va, sp.face, sp.level, DW8_PTR(buf), pitch, w, h, eff_fmt);
            } else {
                dw8_vk_upload_texture_level(sp.parent_va, sp.level, DW8_PTR(buf), pitch, w, h, eff_fmt);
            }
        } else {
            uint32_t parent = rd32(self + 0x1Cu);
            if (buf != 0u && w > 0u && h > 0u && need <= bsz && is_valid_guest_com_va_c(parent) &&
                w == rd32(parent + 0x0Cu) && h == rd32(parent + 0x10u)) {
                dw8_vk_upload_texture_level(parent, 0u, DW8_PTR(buf), pitch, w, h, eff_fmt);
            }
        }
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void surf_GetContainer(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t out  = DW8_ARG(c, 2);
    if (out) {
        uint32_t parent = 0u;
        dw8_subres_parent_entry_t sp;
        if (is_valid_guest_com_va_c(self) && d3d9_subres_parent_get(self, &sp)) {
            parent = sp.parent_va;
        }
        if (!is_valid_guest_com_va_c(parent) && is_valid_guest_com_va_c(self)) {
            parent = rd32(self + 0x1Cu);
        }
        if (is_valid_guest_com_va_c(parent)) {
#if !defined(DW8_ENABLE_DXVK_NATIVE)
            d3d_com_addref_va(parent);
#endif
            wr32(out, parent);
            DW8_RET_STDCALL(c, 3, DW8_S_OK);
            return;
        }
        wr32(out, 0u);
    }
    DW8_RET_STDCALL(c, 3, 0x80004002u /* E_NOINTERFACE */);
}

static uint32_t get_surface_vtbl(void) {
    if (g_vtbl_surface) return g_vtbl_surface;
    static const char *const names[17] = {
        "QueryInterface", "AddRef", "Release", "GetDevice",
        "SetPrivateData", "GetPrivateData", "FreePrivateData",
        "SetPriority", "GetPriority", "PreLoad", "GetType",
        "GetContainer", "GetDesc", "LockRect", "UnlockRect",
        "GetDC", "ReleaseDC"
    };
    static const dw8_shim_fn fns[17] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_res_ok_5,        /* 4  SetPrivateData(5) */
        d3d_res_ok_4,        /* 5  GetPrivateData(4) */
        d3d_res_ok_2,        /* 6  FreePrivateData(2) */
        d3d_res_ok_2,        /* 7  SetPriority(2) */
        d3d_res_ok_1,        /* 8  GetPriority(1) */
        d3d_res_ok_1,        /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        surf_GetContainer,   /* 11 GetContainer(3) */
        surf_GetDesc,        /* 12 GetDesc(2) */
        surf_LockRect,       /* 13 LockRect(4) */
        surf_UnlockRect,     /* 14 UnlockRect(1) */
        d3d_surf_get_dc,     /* 15 GetDC(2) */
        d3d_surf_rel_dc,     /* 16 ReleaseDC(2) */
    };
    g_vtbl_surface = dw8_com_build_vtable("IDirect3DSurface9", names, fns, 17);
    return g_vtbl_surface;
}

/* ============================================================================
 * IDirect3DTexture9 (22 vtable slots)
 * ============================================================================ */
static void tex_SetLOD(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), lod = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_tex_set_lod(self, lod)); return; }
#endif
    (void)self; (void)lod;
    DW8_RET_STDCALL(c, 2, 0u);
}
static void tex_GetLOD(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_tex_get_lod(self)); return; }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, 0u);
}
static void tex_GetLevelCount(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_tex_get_level_count(self)); return; }
#endif
    DW8_RET_STDCALL(c, 1, d3d9_tex_levels_get(self));
}
static void tex_GenerateMipSubLevels(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { dw8_dxvk_tex_generate_mip_sublevels(self); DW8_RET_STDCALL_VOID(c, 1); return; }
#endif
    (void)self;
    DW8_RET_STDCALL_VOID(c, 1);
}

static void tex_GetLevelDesc(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t level = DW8_ARG(c, 1);
    uint32_t desc  = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_tex_get_level_desc(self, level, desc));
        return;
    }
#endif
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  3u); /* D3DRTYPE_TEXTURE */
        wr32(desc + 24, d3d9_mip_dim(rd32(self + 0x0C), level));
        wr32(desc + 28, d3d9_mip_dim(rd32(self + 0x10), level));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void tex_GetSurfaceLevel(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t level = DW8_ARG(c, 1);
    uint32_t out   = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_tex_get_surface_level(self, level, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)level;
    if (out) {
        if (level == 0u) {
            uint32_t cached = vk_surf0_lookup(self);
            if (cached && is_valid_guest_com_va_c(cached)) {
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
                d3d_com_addref_va(cached);
#endif
                wr32(out, cached);
                DW8_RET_STDCALL(c, 3, DW8_S_OK);
                return;
            }
        }
        uint32_t s = alloc_d3d_res(get_surface_vtbl(), 0,
                                   d3d9_mip_dim(rd32(self + 0x0C), level),
                                   d3d9_mip_dim(rd32(self + 0x10), level),
                                   rd32(self + 0x14));
        if (s) {
            wr32(s + 0x1Cu, self);
            d3d9_subres_parent_set(s, self, 0u, (uint16_t)(level & 0xFFFFu), 3u /* D3DRTYPE_TEXTURE */);
        }
        if (level == 0u) {
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
            wr32(s + 0x18u, 2u); /* 1 ref for g_vk_surf0 cache + 1 ref for caller */
#endif
            vk_surf0_store(self, s);
        }
        wr32(out, s);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void tex_LockRect(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t level = DW8_ARG(c, 1);
    uint32_t lr    = DW8_ARG(c, 2);
    uint32_t rect  = DW8_ARG(c, 3);
    uint32_t flags = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_tex_lock_rect(self, level, lr, rect, flags));
        return;
    }
#endif
    (void)flags;
    uint32_t mw    = d3d9_mip_dim(rd32(self + 0x0C), level);
    uint32_t mh    = d3d9_mip_dim(rd32(self + 0x10), level);
    uint32_t fmt   = rd32(self + 0x14);
    uint32_t eff_fmt = fmt ? fmt : 21u;
    uint32_t pitch = 0u;
    uint32_t sz    = d3d9_calc_safe_lock_bytes(eff_fmt, mw, mh, &pitch);
    uint32_t buf   = 0u;
    if (level == 0u) {
        buf = rd32(self + 0x04);
        uint32_t old_sz = rd32(self + 0x08);
        if (!buf || old_sz < sz) {
            if (buf) dw8_heap_free(buf);
            buf = dw8_heap_alloc(sz, 1);
            wr32(self + 0x04, buf);
            wr32(self + 0x08, sz);
        }
    } else {
        buf = d3d9_mip_lock_acquire(self, level, sz);
    }
    uint32_t pbits = d3d9_apply_rect_offset(buf, sz, eff_fmt, mw, mh, pitch, rect);
    if (lr) {
        wr32(lr + 0, pitch);
        wr32(lr + 4, pbits);
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void tex_UnlockRect(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t level = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_tex_unlock_rect(self, level));
        return;
    }
#endif
    if (level > 0u) {
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self) &&
            g_vtbl_texture != 0u && rd32(self + 0x00u) == g_vtbl_texture) {
            uint32_t bsz = 0u;
            uint32_t buf = d3d9_mip_lock_peek(self, level, &bsz);
            if (buf != 0u) {
                uint32_t fmt   = rd32(self + 0x14u);
                uint32_t mw    = d3d9_mip_dim(rd32(self + 0x0Cu), level);
                uint32_t mh    = d3d9_mip_dim(rd32(self + 0x10u), level);
                uint32_t pitch = 0u;
                uint32_t need  = d3d9_calc_exact_slice_bytes(fmt, mw, mh, &pitch);
                if (mw > 0u && mh > 0u && need <= bsz) {
                    dw8_vk_upload_texture_level(self, level, DW8_PTR(buf), pitch, mw, mh, fmt);
                }
            }
        }
#endif
        d3d9_mip_lock_release(self, level);
        DW8_RET_STDCALL(c, 2, DW8_S_OK);
        return;
    }
    if (is_valid_guest_com_va_c(self)) {
        uint32_t fmt = rd32(self + 0x14u);
        uint32_t w   = rd32(self + 0x0Cu);
        uint32_t h   = rd32(self + 0x10u);
        uint32_t buf = rd32(self + 0x04u);
        uint32_t bsz = rd32(self + 0x08u);
        uint32_t pitch = 0u;
        uint32_t need_sz = d3d9_calc_exact_slice_bytes(fmt ? fmt : 21u, w, h, &pitch);
        if (g_vtbl_texture != 0u && rd32(self + 0x00u) == g_vtbl_texture &&
            fmt == 21u && buf != 0u && w > 0u && w <= 128u && h > 0u && h <= 64u &&
            (uint64_t)w * (uint64_t)h * 4ull <= (uint64_t)bsz) {
            int32_t old_spr = d3d9_glyph_tag_get(self);
            int32_t spr     = __builtin_expect(g_d3d9_test_glyph_id_cb != NULL, 0)
                              ? (int32_t)g_d3d9_test_glyph_id_cb(w, h, w * 4u, DW8_PTR(buf))
                              : (int32_t)dw8_rp6_identify_pack7_tex(w, h, w * 4u, DW8_PTR(buf));
            d3d9_glyph_tag_set(self, spr);
            if (old_spr != spr) {
                d3d9_sc_scrub_destroyed_obj(self);
            }
        }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast() && buf != 0u && w > 0u && h > 0u && need_sz <= bsz) {
            dw8_vk_upload_texture_level(self, level, DW8_PTR(buf), pitch, w, h, fmt);
        }
#endif
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void tex_AddDirtyRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t rect = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_tex_add_dirty_rect(self, rect));
        return;
    }
#endif
    (void)self; (void)rect;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static uint32_t get_texture_vtbl(void) {
    if (g_vtbl_texture) return g_vtbl_texture;
    static const dw8_shim_fn fns[22] = {
        d3d_unknown_qi,          /* 0  QueryInterface(3) */
        d3d_unknown_addref,      /* 1  AddRef(1) */
        d3d_unknown_release,     /* 2  Release(1) */
        d3d_res_GetDevice,       /* 3  GetDevice(2) */
        d3d_res_ok_5,            /* 4  SetPrivateData(5) */
        d3d_res_ok_4,            /* 5  GetPrivateData(4) */
        d3d_res_ok_2,            /* 6  FreePrivateData(2) */
        d3d_res_ok_2,            /* 7  SetPriority(2) */
        d3d_res_ok_1,            /* 8  GetPriority(1) */
        d3d_res_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_tex_autogen_2,       /* 14 SetAutoGenFilterType(2) */
        d3d_tex_autogen_1,       /* 15 GetAutoGenFilterType(1) */
        tex_GenerateMipSubLevels,/* 16 GenerateMipSubLevels(1) */
        tex_GetLevelDesc,        /* 17 GetLevelDesc(3) */
        tex_GetSurfaceLevel,     /* 18 GetSurfaceLevel(3) */
        tex_LockRect,            /* 19 LockRect(5) */
        tex_UnlockRect,          /* 20 UnlockRect(2) */
        tex_AddDirtyRect,        /* 21 AddDirtyRect(2) */
    };
    g_vtbl_texture = dw8_com_build_vtable("IDirect3DTexture9", NULL, fns, 22);
    return g_vtbl_texture;
}

/* ============================================================================
 * IDirect3DCubeTexture9 (22 vtable slots, FaceType-aware stdcall counts!)
 * ============================================================================ */
static void cube_GetLevelDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), level = DW8_ARG(c, 1), desc = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_cube_get_level_desc(self, level, desc)); return; }
#endif
    if (desc) {
        uint32_t edge = rd32(self + 0x0C);
        uint32_t medge = d3d9_mip_dim(edge ? edge : 64u, level);
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  5u); /* D3DRTYPE_CUBETEXTURE */
        wr32(desc + 24, medge);
        wr32(desc + 28, medge);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void cube_GetCubeMapSurface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), level = DW8_ARG(c, 2), out = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_cube_get_cubemap_surface(self, face, level, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 4, hr);
        return;
    }
#endif
    if (out) {
        uint32_t edge = rd32(self + 0x0C);
        uint32_t medge = d3d9_mip_dim(edge ? edge : 64u, level);
        uint32_t s = alloc_d3d_res(get_surface_vtbl(), 0, medge, medge, rd32(self + 0x14));
        if (s) {
            wr32(s + 0x1Cu, self);
            d3d9_subres_parent_set(s, self, (uint8_t)(face & 0xFFu), (uint16_t)(level & 0xFFFFu),
                                   5u /* D3DRTYPE_CUBETEXTURE */);
        }
        wr32(out, s);
    }
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void cube_LockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), level = DW8_ARG(c, 2);
    uint32_t lr = DW8_ARG(c, 3), rect = DW8_ARG(c, 4), flags = DW8_ARG(c, 5);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 6, dw8_dxvk_cube_lock_rect(self, face, level, lr, rect, flags)); return; }
#endif
    (void)flags;
    uint32_t edge = rd32(self + 0x0C);
    if (!edge) edge = 64u;
    uint32_t fmt = rd32(self + 0x14);
    if (!fmt) fmt = 21u;
    uint32_t eff_face = (face < 6u) ? face : 0u;
    uint32_t medge = d3d9_mip_dim(edge, level);
    uint32_t pitch = 0u;
    uint32_t sz = d3d9_calc_safe_lock_bytes(fmt, medge, medge, &pitch);
    uint32_t buf = 0u;
    if (level == 0u) {
        uint32_t total_lv0 = sz * 6u;
        uint32_t base_buf = rd32(self + 0x04);
        uint32_t old_sz = rd32(self + 0x08);
        if (!base_buf || old_sz < total_lv0) {
            if (base_buf) dw8_heap_free(base_buf);
            base_buf = dw8_heap_alloc(total_lv0, 1);
            wr32(self + 0x04, base_buf);
            wr32(self + 0x08, total_lv0);
        }
        buf = base_buf ? (base_buf + eff_face * sz) : 0u;
    } else {
        uint32_t subres = ((eff_face & 0xFFu) << 16) | (level & 0xFFFFu);
        buf = d3d9_mip_lock_acquire(self, subres, sz);
    }
    uint32_t pbits = d3d9_apply_rect_offset(buf, sz, fmt, medge, medge, pitch, rect);
    if (lr) { wr32(lr + 0, pitch); wr32(lr + 4, pbits); }
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}
static void cube_UnlockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), level = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_cube_unlock_rect(self, face, level)); return; }
#endif
    if (level > 0u) {
        uint32_t subres = ((face & 0xFFu) << 16) | (level & 0xFFFFu);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast() && face < 6u && is_valid_guest_com_va_c(self)) {
            uint32_t bsz = 0u;
            uint32_t buf = d3d9_mip_lock_peek(self, subres, &bsz);
            if (buf != 0u) {
                uint32_t edge  = rd32(self + 0x0Cu);
                uint32_t fmt   = rd32(self + 0x14u);
                uint32_t medge = d3d9_mip_dim(edge ? edge : 64u, level);
                uint32_t pitch = 0u;
                uint32_t need  = d3d9_calc_exact_slice_bytes(fmt ? fmt : 21u, medge, medge, &pitch);
                if (medge > 0u && need <= bsz) {
                    dw8_vk_upload_cube_face(self, face, level, DW8_PTR(buf), pitch, medge, medge, fmt ? fmt : 21u);
                }
            }
        }
#endif
        d3d9_mip_lock_release(self, subres);
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && face < 6u && is_valid_guest_com_va_c(self)) {
        uint32_t edge = rd32(self + 0x0Cu), fmt = rd32(self + 0x14u);
        uint32_t eff_edge = edge ? edge : 64u;
        uint32_t eff_fmt = fmt ? fmt : 21u;
        uint32_t base_buf = rd32(self + 0x04u), bsz = rd32(self + 0x08u);
        uint32_t pitch = 0u;
        uint32_t face_stride = d3d9_calc_safe_lock_bytes(eff_fmt, eff_edge, eff_edge, &pitch);
        uint32_t need = d3d9_calc_exact_slice_bytes(eff_fmt, eff_edge, eff_edge, NULL);
        uint64_t face_off = (base_buf != 0u && (uint64_t)face_stride * 6ull <= (uint64_t)bsz)
                            ? ((uint64_t)face * (uint64_t)face_stride)
                            : 0ull;
        if (base_buf != 0u && edge > 0u && face_off + (uint64_t)need <= (uint64_t)bsz) {
            dw8_vk_upload_cube_face(self, face, 0u, DW8_PTR(base_buf + (uint32_t)face_off),
                                    pitch, eff_edge, eff_edge, eff_fmt);
        }
    }
#endif
    (void)self; (void)face; (void)level;
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void cube_AddDirtyRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), rect = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_cube_add_dirty_rect(self, face, rect)); return; }
#endif
    (void)self; (void)face; (void)rect;
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static uint32_t get_cubetex_vtbl(void) {
    if (g_vtbl_cubetex) return g_vtbl_cubetex;
    static const dw8_shim_fn fns[22] = {
        d3d_unknown_qi,          /* 0  QueryInterface(3) */
        d3d_unknown_addref,      /* 1  AddRef(1) */
        d3d_unknown_release,     /* 2  Release(1) */
        d3d_res_GetDevice,       /* 3  GetDevice(2) */
        d3d_res_ok_5,            /* 4  SetPrivateData(5) */
        d3d_res_ok_4,            /* 5  GetPrivateData(4) */
        d3d_res_ok_2,            /* 6  FreePrivateData(2) */
        d3d_res_ok_2,            /* 7  SetPriority(2) */
        d3d_res_ok_1,            /* 8  GetPriority(1) */
        d3d_res_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_tex_autogen_2,       /* 14 SetAutoGenFilterType(2) */
        d3d_tex_autogen_1,       /* 15 GetAutoGenFilterType(1) */
        tex_GenerateMipSubLevels,/* 16 GenerateMipSubLevels(1) */
        cube_GetLevelDesc,       /* 17 GetLevelDesc(3) */
        cube_GetCubeMapSurface,  /* 18 GetCubeMapSurface(4) */
        cube_LockRect,           /* 19 LockRect(6) */
        cube_UnlockRect,         /* 20 UnlockRect(3) */
        cube_AddDirtyRect,       /* 21 AddDirtyRect(3) */
    };
    g_vtbl_cubetex = dw8_com_build_vtable("IDirect3DCubeTexture9", NULL, fns, 22);
    return g_vtbl_cubetex;
}

/* ============================================================================
 * IDirect3DVolume9 (11 vtable slots) & IDirect3DVolumeTexture9 (22 vtable slots)
 * ============================================================================ */
static void vol_GetDevice(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t dev_va = 0;
        uint32_t hr = dw8_dxvk_vol_get_device(self, &dev_va);
        if (out) wr32(out, dev_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    (void)self;
    if (out) {
        if (g_active_dev_va) d3d_com_addref_va(g_active_dev_va);
        wr32(out, g_active_dev_va);
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
    return;
#endif
    (void)self;
    if (out) wr32(out, 0u);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void vol_GetContainer(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), iid = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t container_va = 0;
        uint32_t hr = dw8_dxvk_vol_get_container(self, iid, &container_va);
        if (out) wr32(out, container_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)iid;
    if (!out) {
        DW8_RET_STDCALL(c, 3, 0x8876086Cu /* D3DERR_INVALIDCALL */);
        return;
    }
    dw8_subres_parent_entry_t sp;
    if (is_valid_guest_com_va_c(self) && d3d9_subres_parent_get(self, &sp) &&
        is_valid_guest_com_va_c(sp.parent_va)) {
#if !defined(DW8_ENABLE_DXVK_NATIVE)
        d3d_com_addref_va(sp.parent_va);
#endif
        wr32(out, sp.parent_va);
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }
    wr32(out, 0u);
    DW8_RET_STDCALL(c, 3, 0x80004002u /* E_NOINTERFACE */);
}

static void stub_write_vol_desc(uint32_t self, uint32_t desc, uint32_t level) {
    if (!desc) return;
    uint32_t d0 = rd32(self + 0x1Cu);
    if (d0 == 0u || d0 == 0xFFFFFFFFu) d0 = 1u;
    memset(DW8_PTR(desc), 0, 28u);
    wr32(desc + 0u,  rd32(self + 0x14u));
    wr32(desc + 4u,  4u); /* D3DRTYPE_VOLUME */
    wr32(desc + 16u, d3d9_mip_dim(rd32(self + 0x0Cu), level));
    wr32(desc + 20u, d3d9_mip_dim(rd32(self + 0x10u), level));
    wr32(desc + 24u, d3d9_mip_dim(d0, level));
}

static void stub_lock_box_fallback(uint32_t self, uint32_t level, uint32_t lb, uint32_t box) {
    uint32_t w0 = rd32(self + 0x0Cu);
    uint32_t h0 = rd32(self + 0x10u);
    uint32_t d0 = rd32(self + 0x1Cu);
    uint32_t fmt = rd32(self + 0x14u);
    if (d0 == 0u || d0 == 0xFFFFFFFFu) d0 = 1u;
    if (!fmt) fmt = 21u;
    uint32_t mw = d3d9_mip_dim(w0 ? w0 : 16u, level);
    uint32_t mh = d3d9_mip_dim(h0 ? h0 : 16u, level);
    uint32_t md = d3d9_mip_dim(d0, level);
    uint32_t row_pitch = 0u;
    uint32_t slice_pitch = d3d9_calc_exact_slice_bytes(fmt, mw, mh, &row_pitch);
    uint64_t sz64 = (uint64_t)d3d9_calc_safe_lock_bytes(fmt, mw, mh, NULL) * (uint64_t)md;
    if (sz64 < 64ull) sz64 = 64ull;
    if (sz64 > 32ull * 1024ull * 1024ull) sz64 = 32ull * 1024ull * 1024ull;
    uint32_t sz = (uint32_t)sz64;
    uint32_t buf = 0u;
    if (level == 0u) {
        buf = rd32(self + 0x04u);
        uint32_t old_sz = rd32(self + 0x08u);
        if (!buf || old_sz < sz) {
            if (buf) dw8_heap_free(buf);
            buf = dw8_heap_alloc(sz, 1);
            wr32(self + 0x04u, buf);
            wr32(self + 0x08u, sz);
        }
    } else {
        buf = d3d9_mip_lock_acquire(self, 0x80000000u | level, sz);
    }
    uint32_t pbits = d3d9_apply_box_offset(buf, sz, fmt, mw, mh, md, row_pitch, slice_pitch, box);
    if (lb) {
        wr32(lb + 0u, row_pitch);
        wr32(lb + 4u, slice_pitch);
        wr32(lb + 8u, pbits);
    }
}

static void vol_GetDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), desc = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_vol_get_desc(self, desc));
        return;
    }
#endif
    stub_write_vol_desc(self, desc, 0u);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void vol_LockBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), lb = DW8_ARG(c, 1), box = DW8_ARG(c, 2), flags = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_vol_lock_box(self, lb, box, flags));
        return;
    }
#endif
    (void)flags;
    stub_lock_box_fallback(self, 0u, lb, box);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void vol_UnlockBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_vol_unlock_box(self));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self)) {
        dw8_subres_parent_entry_t sp;
        if (d3d9_subres_parent_get(self, &sp) && sp.rtype == 4u &&
            is_valid_guest_com_va_c(sp.parent_va)) {
            uint32_t w   = rd32(self + 0x0Cu);
            uint32_t h   = rd32(self + 0x10u);
            uint32_t fmt = rd32(self + 0x14u);
            uint32_t d   = rd32(self + 0x1Cu);
            if (d == 0u || d == 0xFFFFFFFFu) d = 1u;
            if (!fmt) fmt = 21u;
            uint32_t buf = rd32(self + 0x04u), bsz = rd32(self + 0x08u);
            uint32_t row_pitch = 0u;
            uint32_t slice_pitch = d3d9_calc_exact_slice_bytes(fmt, w, h, &row_pitch);
            if (buf != 0u && w > 0u && h > 0u && (uint64_t)slice_pitch * (uint64_t)d <= (uint64_t)bsz) {
                dw8_vk_upload_volume_box(sp.parent_va, sp.level, DW8_PTR(buf),
                                         row_pitch, slice_pitch, w, h, d, fmt);
            }
        }
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static uint32_t get_volume_vtbl(void) {
    if (g_vtbl_volume) return g_vtbl_volume;
    static const dw8_shim_fn fns[11] = {
        d3d_unknown_qi,          /* 0  QueryInterface(3) */
        d3d_unknown_addref,      /* 1  AddRef(1) */
        d3d_unknown_release,     /* 2  Release(1) */
        vol_GetDevice,           /* 3  GetDevice(2) */
        d3d_res_ok_5,            /* 4  SetPrivateData(5) */
        d3d_res_ok_4,            /* 5  GetPrivateData(4) */
        d3d_res_ok_2,            /* 6  FreePrivateData(2) */
        vol_GetContainer,        /* 7  GetContainer(3) */
        vol_GetDesc,             /* 8  GetDesc(2) */
        vol_LockBox,             /* 9  LockBox(4) */
        vol_UnlockBox,           /* 10 UnlockBox(1) */
    };
    g_vtbl_volume = dw8_com_build_vtable("IDirect3DVolume9", NULL, fns, 11);
    return g_vtbl_volume;
}

static void voltex_GetLevelDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), level = DW8_ARG(c, 1), desc = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_voltex_get_level_desc(self, level, desc));
        return;
    }
#endif
    stub_write_vol_desc(self, desc, level);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void voltex_GetVolumeLevel(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), level = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t vol_va = 0;
        uint32_t hr = dw8_dxvk_voltex_get_volume_level(self, level, &vol_va);
        if (out) wr32(out, vol_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    if (out) {
        uint32_t d0 = rd32(self + 0x1Cu);
        if (d0 == 0u || d0 == 0xFFFFFFFFu) d0 = 1u;
        uint32_t v = alloc_d3d_res(get_volume_vtbl(), 0,
                                   d3d9_mip_dim(rd32(self + 0x0Cu), level),
                                   d3d9_mip_dim(rd32(self + 0x10u), level),
                                   rd32(self + 0x14u));
        if (v) {
            wr32(v + 0x1Cu, d3d9_mip_dim(d0, level));
            d3d9_subres_parent_set(v, self, 0u, (uint16_t)(level & 0xFFFFu),
                                   4u /* D3DRTYPE_VOLUMETEXTURE */);
        }
        wr32(out, v);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void voltex_LockBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), level = DW8_ARG(c, 1), lb = DW8_ARG(c, 2);
    uint32_t box = DW8_ARG(c, 3), flags = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_voltex_lock_box(self, level, lb, box, flags));
        return;
    }
#endif
    (void)flags;
    stub_lock_box_fallback(self, level, lb, box);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void voltex_UnlockBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), level = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_voltex_unlock_box(self, level));
        return;
    }
#endif
    if (level > 0u) {
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self)) {
            uint32_t bsz = 0u;
            uint32_t buf = d3d9_mip_lock_peek(self, 0x80000000u | level, &bsz);
            if (buf != 0u) {
                uint32_t w0  = rd32(self + 0x0Cu);
                uint32_t h0  = rd32(self + 0x10u);
                uint32_t fmt = rd32(self + 0x14u);
                uint32_t d0  = rd32(self + 0x1Cu);
                if (d0 == 0u || d0 == 0xFFFFFFFFu) d0 = 1u;
                if (!fmt) fmt = 21u;
                uint32_t mw = d3d9_mip_dim(w0 ? w0 : 1u, level);
                uint32_t mh = d3d9_mip_dim(h0 ? h0 : 1u, level);
                uint32_t md = d3d9_mip_dim(d0, level);
                uint32_t row_pitch = 0u;
                uint32_t slice_pitch = d3d9_calc_exact_slice_bytes(fmt, mw, mh, &row_pitch);
                if (mw > 0u && mh > 0u && md > 0u &&
                    (uint64_t)slice_pitch * (uint64_t)md <= (uint64_t)bsz) {
                    dw8_vk_upload_volume_box(self, level, DW8_PTR(buf),
                                             row_pitch, slice_pitch, mw, mh, md, fmt);
                }
            }
        }
#endif
        d3d9_mip_lock_release(self, 0x80000000u | level);
        DW8_RET_STDCALL(c, 2, DW8_S_OK);
        return;
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self)) {
        uint32_t w = rd32(self + 0x0Cu), h = rd32(self + 0x10u), fmt = rd32(self + 0x14u);
        uint32_t d = rd32(self + 0x1Cu);
        if (d == 0u || d == 0xFFFFFFFFu) d = 1u;
        if (!fmt) fmt = 21u;
        uint32_t buf = rd32(self + 0x04u), bsz = rd32(self + 0x08u);
        uint32_t row_pitch = 0u;
        uint32_t slice_pitch = d3d9_calc_exact_slice_bytes(fmt, w, h, &row_pitch);
        if (buf != 0u && w > 0u && h > 0u && (uint64_t)slice_pitch * d <= bsz) {
            dw8_vk_upload_volume_box(self, 0u, DW8_PTR(buf), row_pitch, slice_pitch, w, h, d, fmt);
        }
    }
#endif
    (void)self; (void)level;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void voltex_AddDirtyBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), box = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_voltex_add_dirty_box(self, box));
        return;
    }
#endif
    (void)self; (void)box;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static uint32_t get_voltex_vtbl(void) {
    if (g_vtbl_voltex) return g_vtbl_voltex;
    static const dw8_shim_fn fns[22] = {
        d3d_unknown_qi,          /* 0  QueryInterface(3) */
        d3d_unknown_addref,      /* 1  AddRef(1) */
        d3d_unknown_release,     /* 2  Release(1) */
        d3d_res_GetDevice,       /* 3  GetDevice(2) */
        d3d_res_ok_5,            /* 4  SetPrivateData(5) */
        d3d_res_ok_4,            /* 5  GetPrivateData(4) */
        d3d_res_ok_2,            /* 6  FreePrivateData(2) */
        d3d_res_ok_2,            /* 7  SetPriority(2) */
        d3d_res_ok_1,            /* 8  GetPriority(1) */
        d3d_res_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_tex_autogen_2,       /* 14 SetAutoGenFilterType(2) */
        d3d_tex_autogen_1,       /* 15 GetAutoGenFilterType(1) */
        tex_GenerateMipSubLevels,/* 16 GenerateMipSubLevels(1) */
        voltex_GetLevelDesc,     /* 17 GetLevelDesc(3) */
        voltex_GetVolumeLevel,   /* 18 GetVolumeLevel(3) */
        voltex_LockBox,          /* 19 LockBox(5) */
        voltex_UnlockBox,        /* 20 UnlockBox(2) */
        voltex_AddDirtyBox,      /* 21 AddDirtyBox(2) */
    };
    g_vtbl_voltex = dw8_com_build_vtable("IDirect3DVolumeTexture9", NULL, fns, 22);
    return g_vtbl_voltex;
}

/* ============================================================================
 * IDirect3DVertexBuffer9 / IDirect3DIndexBuffer9 (14 vtable slots)
 * ============================================================================ */
static void buf_Lock(CPU *c) {
    uint32_t self   = DW8_ARG(c, 0);
    uint32_t offset = DW8_ARG(c, 1);
    uint32_t size   = DW8_ARG(c, 2);
    uint32_t ppdata = DW8_ARG(c, 3);
    uint32_t flags  = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_buf_lock(self, offset, size, ppdata, flags));
        return;
    }
#endif
    (void)flags;
    uint32_t buf = rd32(self + 0x04);
    uint32_t bsz = rd32(self + 0x08);
    if (!buf) {
        bsz = rd32(self + 0x0C);
        if (bsz < offset + size) bsz = offset + size;
        if (bsz < 4096u) bsz = 4096u;
        buf = dw8_heap_alloc(bsz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, bsz);
    }
    uint32_t eff_off = (offset < bsz) ? offset : 0u;
    uint32_t eff_sz  = (size == 0u || eff_off + size > bsz) ? (bsz - eff_off) : size;
    wr32(self + 0x10u, eff_off);
    wr32(self + 0x14u, eff_sz);
    wr32(self + 0x1Cu, flags);
    if (ppdata) wr32(ppdata, buf + eff_off);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void buf_Unlock(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_buf_unlock(self));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && is_valid_guest_com_va_c(self)) {
        uint32_t buf   = rd32(self + 0x04u);
        uint32_t bsz   = rd32(self + 0x08u);
        uint32_t loff  = rd32(self + 0x10u);
        uint32_t lsz   = rd32(self + 0x14u);
        uint32_t flags = rd32(self + 0x1Cu);
        if (flags == 0xFFFFFFFFu) { loff = 0u; lsz = bsz; flags = 0u; }
        if ((flags & 0x10u /* D3DLOCK_READONLY */) == 0u && buf && bsz) {
            if (loff >= bsz) loff = 0u;
            if (lsz == 0u || loff + lsz > bsz) lsz = bsz - loff;
            dw8_vk_upload_buffer(self, loff, lsz, (const uint8_t *)DW8_PTR(buf) + loff, flags);
        }
        wr32(self + 0x1Cu, 0xFFFFFFFFu);
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void buf_GetDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), desc = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_buf_get_desc(self, desc));
        return;
    }
#endif
    if (desc && is_valid_guest_com_va_c(self)) {
        uint32_t vtbl = rd32(self);
        uint32_t sz   = rd32(self + 0x0Cu);
        if (vtbl == g_vtbl_ibuffer || vtbl == g_vtbl_ibuffer32) {
            memset(DW8_PTR(desc), 0, 20u);
            wr32(desc + 0u,  (vtbl == g_vtbl_ibuffer32) ? 102u : 101u); /* D3DFMT_INDEX32 / INDEX16 */
            wr32(desc + 4u,  7u); /* D3DRTYPE_INDEXBUFFER */
            wr32(desc + 8u,  0u); /* Usage */
            wr32(desc + 12u, 1u); /* D3DPOOL_MANAGED */
            wr32(desc + 16u, sz); /* Size */
        } else {
            memset(DW8_PTR(desc), 0, 24u);
            wr32(desc + 0u,  0u); /* Format = UNKNOWN */
            wr32(desc + 4u,  6u); /* D3DRTYPE_VERTEXBUFFER */
            wr32(desc + 8u,  0u); /* Usage */
            wr32(desc + 12u, 1u); /* D3DPOOL_MANAGED */
            wr32(desc + 16u, sz); /* Size */
            wr32(desc + 20u, 0u); /* FVF */
        }
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static uint32_t get_buffer_vtbl(void) {
    if (g_vtbl_buffer) return g_vtbl_buffer;
    static const dw8_shim_fn fns[14] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_res_ok_5,        /* 4  SetPrivateData(5) */
        d3d_res_ok_4,        /* 5  GetPrivateData(4) */
        d3d_res_ok_2,        /* 6  FreePrivateData(2) */
        d3d_res_ok_2,        /* 7  SetPriority(2) */
        d3d_res_ok_1,        /* 8  GetPriority(1) */
        d3d_res_ok_1,        /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        buf_Lock,            /* 11 Lock(5) */
        buf_Unlock,          /* 12 Unlock(1) */
        buf_GetDesc,         /* 13 GetDesc(2) */
    };
    g_vtbl_buffer = dw8_com_build_vtable("IDirect3DBuffer9", NULL, fns, 14);
    return g_vtbl_buffer;
}

static uint32_t get_ibuffer_vtbl(int is_32) {
    static const dw8_shim_fn fns[14] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_res_ok_5,        /* 4  SetPrivateData(5) */
        d3d_res_ok_4,        /* 5  GetPrivateData(4) */
        d3d_res_ok_2,        /* 6  FreePrivateData(2) */
        d3d_res_ok_2,        /* 7  SetPriority(2) */
        d3d_res_ok_1,        /* 8  GetPriority(1) */
        d3d_res_ok_1,        /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        buf_Lock,            /* 11 Lock(5) */
        buf_Unlock,          /* 12 Unlock(1) */
        buf_GetDesc,         /* 13 GetDesc(2) */
    };
    if (is_32) {
        if (!g_vtbl_ibuffer32) {
            g_vtbl_ibuffer32 = dw8_com_build_vtable("IDirect3DIndexBuffer9_32", NULL, fns, 14);
        }
        return g_vtbl_ibuffer32;
    }
    if (!g_vtbl_ibuffer) {
        g_vtbl_ibuffer = dw8_com_build_vtable("IDirect3DIndexBuffer9_16", NULL, fns, 14);
    }
    return g_vtbl_ibuffer;
}

/* ============================================================================
 * IDirect3DStateBlock9 (6 slots), IDirect3DQuery9 (8 slots), Shaders/VDecl (8)
 * ============================================================================ */
static void sb_Capture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_sb_capture(self)); return; }
#else
    if (is_valid_guest_com_va_c(self)) {
        dw8_vk_sb_t *dst = vk_sb_get_slot(rd32(self + 0x1Cu));
        if (dst) vk_sb_capture_from_live(dst);
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void sb_Apply(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    d3d9_sc_invalidate_keep_dev();
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t hr = dw8_dxvk_sb_apply(self);
        if (hr == DW8_S_OK) {
            dw8_dxvk_sync_shader_consts(&g_vs_const_f[0][0], &g_vs_const_i[0][0], g_vs_const_b,
                                        &g_ps_const_f[0][0], &g_ps_const_i[0][0], g_ps_const_b);
        }
        DW8_RET_STDCALL(c, 1, hr);
        return;
    }
#else
    if (is_valid_guest_com_va_c(self)) {
        const dw8_vk_sb_t *src = vk_sb_get_slot(rd32(self + 0x1Cu));
        if (src) vk_sb_apply_to_backend(src);
    }
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static uint32_t get_stateblock_vtbl(void) {
    if (g_vtbl_stateblock) return g_vtbl_stateblock;
    static const dw8_shim_fn fns[6] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, sb_Capture, sb_Apply
    };
    g_vtbl_stateblock = dw8_com_build_vtable("IDirect3DStateBlock9", NULL, fns, 6);
    return g_vtbl_stateblock;
}

static void query_Issue(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), flags = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_query_issue(self, flags)); return; }
#endif
    (void)self; (void)flags;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void query_GetData(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), data = DW8_ARG(c, 1), sz = DW8_ARG(c, 2), flags = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 4, dw8_dxvk_query_get_data(self, data, sz, flags)); return; }
#endif
    (void)self; (void)flags;
    if (data && sz) memset(DW8_PTR(data), 0, sz);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static uint32_t get_query_vtbl(void) {
    if (g_vtbl_query) return g_vtbl_query;
    static const dw8_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, d3d_query_ok_1, d3d_query_ok_1, query_Issue, query_GetData
    };
    g_vtbl_query = dw8_com_build_vtable("IDirect3DQuery9", NULL, fns, 8);
    return g_vtbl_query;
}

static void shader_or_decl_GetData(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), p_out = DW8_ARG(c, 1), p_sz = DW8_ARG(c, 2);
    if (is_valid_guest_com_va_c(self)) {
        uint32_t kind  = rd32(self + 0x14u);
        uint32_t bytes = rd32(self + 0x0Cu);
        uint32_t count = rd32(self + 0x10u);
        uint32_t data  = rd32(self + 0x04u);
        if (p_sz) wr32(p_sz, (kind == 2u) ? count : bytes);
        if (p_out && data && bytes) {
            memcpy(DW8_PTR(p_out), DW8_PTR(data), bytes);
        }
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static uint32_t get_shader_vtbl(void) {
    if (g_vtbl_shader) return g_vtbl_shader;
    static const dw8_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, shader_or_decl_GetData, d3d_shader_ok_2, d3d_shader_ok_2, d3d_shader_ok_1
    };
    g_vtbl_shader = dw8_com_build_vtable("IDirect3DShaderOrDecl9", NULL, fns, 8);
    return g_vtbl_shader;
}

/* ============================================================================
 * Device shader constant setters/getters wired to shared register file
 * ============================================================================ */
static void dev_SetVSConstF(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_f(0, reg, (const float *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetVSConstF(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_f(0, reg, (float *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetVSConstI(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_i(0, reg, (const int32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetVSConstI(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_i(0, reg, (int32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetVSConstB(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_b(0, reg, (const uint32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetVSConstB(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_b(0, reg, (uint32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetPSConstF(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_f(1, reg, (const float *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetPSConstF(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_f(1, reg, (float *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetPSConstI(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_i(1, reg, (const int32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetPSConstI(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_i(1, reg, (int32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetPSConstB(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_set_shader_const_b(1, reg, (const uint32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetPSConstB(CPU *c) {
    uint32_t reg = DW8_ARG(c, 1), data = DW8_ARG(c, 2), cnt = DW8_ARG(c, 3);
    if (data) dw8_d3d9_get_shader_const_b(1, reg, (uint32_t *)DW8_PTR(data), cnt);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

/* ============================================================================
 * IDirect3DDevice9 (119 vtable slots, exact __stdcall argument counts)
 * ============================================================================ */
static void dev_GetDeviceCaps(CPU *c);

static void dev_TestCooperativeLevel(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_test_cooperative_level(DW8_ARG(c, 0))); return; }
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void dev_GetAvailableTextureMem(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_get_available_texture_mem(DW8_ARG(c, 0))); return; }
#endif
    DW8_RET_STDCALL(c, 1, 512u * 1024u * 1024u);
}
static void dev_EvictManagedResources(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_evict_managed_resources(DW8_ARG(c, 0))); return; }
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void dev_GetDirect3D(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t d3d_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_direct3d(self, &d3d_va);
        if (out) wr32(out, d3d_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    (void)self;
    if (out) {
        if (g_active_d3d9_va) d3d_com_addref_va(g_active_d3d9_va);
        wr32(out, g_active_d3d9_va);
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
    return;
#endif
    (void)self; (void)out;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetDisplayMode(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), sc = DW8_ARG(c, 1), pmode = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_display_mode(self, sc, pmode)); return; }
#endif
    (void)sc;
    if (pmode) {
        uint32_t w = 0u, h = 0u;
        d3d9_get_active_bb_dims(self, &w, &h);
        wr32(pmode + 0, w); wr32(pmode + 4, h); wr32(pmode + 8, 60u); wr32(pmode + 12, 22u);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetCreationParameters(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), params = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_creation_parameters(self, params)); return; }
#elif defined(DW8_ENABLE_VK_ADRENO)
    (void)self;
    if (params) {
        wr32(params + 0x00u, 0u);                      /* AdapterOrdinal */
        wr32(params + 0x04u, 1u);                      /* D3DDEVTYPE_HAL */
        wr32(params + 0x08u, g_active_focus_hwnd);     /* hFocusWindow */
        wr32(params + 0x0Cu, g_active_behavior_flags); /* BehaviorFlags */
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
    return;
#endif
    (void)self; (void)params;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_Reset(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), pp = DW8_ARG(c, 1);
    rp6_glyph_release_cache();
    d3d9_sc_set_sb_recording(0);
    d3d9_sc_invalidate_all(self);
    d3d9_reset_shader_const_cache();
    memset(g_stub_clip_planes, 0, sizeof(g_stub_clip_planes));
    d3d9_reset_stub_gamma_ramp();
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t hr = dw8_dxvk_dev_reset(self, pp);
        if (hr == DW8_S_OK && pp) {
            uint32_t rw = rd32(pp + 0x00u), rh = rd32(pp + 0x04u);
            if (rw > 0u && rh > 0u) {
                g_d3d9_active_bb_w = rw;
                g_d3d9_active_bb_h = rh;
            }
        }
#if defined(DW8_ENABLE_KTGL_HOOK)
        dw8_ktgl_reset_constants();
#endif
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#else
    {
        uint32_t def_w = 0u, def_h = 0u;
        d3d9_get_active_bb_dims(self, &def_w, &def_h);
        uint32_t w = pp ? rd32(pp + 0x00u) : def_w;
        uint32_t h = pp ? rd32(pp + 0x04u) : def_h;
        if (!w) w = def_w;
        if (!h) h = def_h;
        uint32_t fmt = pp ? rd32(pp + 0x08u) : 21u;
        if (!fmt) fmt = 21u;
        uint32_t enable_ds = pp ? rd32(pp + 0x24u) : 1u;
        uint32_t dsfmt = (pp && enable_ds) ? rd32(pp + 0x28u) : 75u;
        if (!dsfmt) dsfmt = 75u;
        const char *fw = getenv("DW8_FORCE_WINDOWED");
        int win = (fw && fw[0] == '1') ? 1 : (pp ? (int)rd32(pp + 0x20u) : 1);
        if (pp) {
            wr32(pp + 0x00u, w);
            wr32(pp + 0x04u, h);
            wr32(pp + 0x08u, fmt);
            if (rd32(pp + 0x0Cu) == 0u) wr32(pp + 0x0Cu, 1u);
            wr32(pp + 0x20u, (uint32_t)win);
            if (win) wr32(pp + 0x30u, 0u);
        }
        g_d3d9_active_bb_w = w;
        g_d3d9_active_bb_h = h;
        if (is_valid_guest_com_va_c(self)) {
            wr32(self + 0x0Cu, w);
            wr32(self + 0x10u, h);
        }
        memset(&g_vk_sb_rec, 0, sizeof(g_vk_sb_rec));
        vk_sb_seed_defaults(&g_vk_live, w, h);
        vk_reset_surface_singletons(w, h, fmt, dsfmt);
#ifdef DW8_ENABLE_VK_ADRENO
        dw8_ktgl_reset_constants();
        if (dw8_vk_active_fast()) {
            dw8_vk_set_gamma_ramp(0u, &g_stub_gamma_ramp[0][0]);
            dw8_vk_d3d9_reset(w, h, fmt, dsfmt, win);
        }
#endif
    }
#endif
    (void)self; (void)pp;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_SetGammaRamp(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), swapchain = DW8_ARG(c, 1);
    uint32_t flags = DW8_ARG(c, 2), ramp = DW8_ARG(c, 3);
    if (swapchain == 0u && ramp != 0u) {
        memcpy(g_stub_gamma_ramp, DW8_PTR(ramp), sizeof(g_stub_gamma_ramp));
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        dw8_dxvk_dev_set_gamma_ramp(self, swapchain, flags, ramp);
        DW8_RET_STDCALL(c, 4, DW8_S_OK);
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (swapchain == 0u && ramp != 0u && dw8_vk_active_fast()) {
        dw8_vk_set_gamma_ramp(flags, &g_stub_gamma_ramp[0][0]);
    }
#endif
    (void)self; (void)flags;
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void dev_GetGammaRamp(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), swapchain = DW8_ARG(c, 1), ramp = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        dw8_dxvk_dev_get_gamma_ramp(self, swapchain, ramp);
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }
#endif
    (void)self; (void)swapchain;
    if (ramp != 0u) {
        memcpy(DW8_PTR(ramp), g_stub_gamma_ramp, sizeof(g_stub_gamma_ramp));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void dev_CreateTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), w = DW8_ARG(c, 1), h = DW8_ARG(c, 2);
    uint32_t levels = DW8_ARG(c, 3), usage = DW8_ARG(c, 4), fmt = DW8_ARG(c, 5), pool = DW8_ARG(c, 6);
    uint32_t out = DW8_ARG(c, 7);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t tex_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_texture(self, w, h, levels, usage, fmt, pool, &tex_va);
        if (out) wr32(out, tex_va);
        DW8_RET_STDCALL(c, 9, hr);
        return;
    }
#endif
    (void)self; (void)pool;
    uint32_t tex_va = alloc_d3d_res(get_texture_vtbl(), 0, w, h, fmt);
    if (tex_va) {
        uint32_t full_m = d3d9_calc_full_mips(w ? w : 1u, h ? h : 1u);
        uint32_t eff_m = ((usage & 3u) == 0u) ? ((levels == 0u) ? full_m : (levels < full_m ? levels : full_m)) : 1u;
        d3d9_tex_levels_set(tex_va, eff_m);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_create_texture(tex_va, w, h, levels, usage, fmt, pool);
#endif
    if (out) wr32(out, tex_va);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateVolumeTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), depth = DW8_ARG(c, 3);
    uint32_t levels = DW8_ARG(c, 4), usage = DW8_ARG(c, 5), fmt = DW8_ARG(c, 6), pool = DW8_ARG(c, 7);
    uint32_t out = DW8_ARG(c, 8);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t tex_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_volume_texture(self, w, h, depth, levels, usage, fmt, pool, &tex_va);
        if (out) wr32(out, tex_va);
        DW8_RET_STDCALL(c, 10, hr);
        return;
    }
#endif
    (void)self;
    uint32_t ew = w ? w : 1u, eh = h ? h : 1u, ed = depth ? depth : 1u;
    uint32_t tex_va = alloc_d3d_res(get_voltex_vtbl(), 0, ew, eh, fmt ? fmt : 21u);
    if (tex_va) {
        wr32(tex_va + 0x1Cu, ed);
        uint32_t max_wh = (ew > eh) ? ew : eh;
        uint32_t full_m = d3d9_calc_full_mips(max_wh, ed);
        uint32_t eff_m  = ((usage & 3u) == 0u) ? ((levels == 0u) ? full_m : (levels < full_m ? levels : full_m)) : 1u;
        d3d9_tex_levels_set(tex_va, eff_m);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && tex_va) {
        dw8_vk_create_volume_texture(tex_va, ew, eh, ed,
                                     levels, usage, fmt ? fmt : 21u, pool);
    }
#else
    (void)levels; (void)usage; (void)pool;
#endif
    if (out) wr32(out, tex_va);
    DW8_RET_STDCALL(c, 10, DW8_S_OK);
}
static void dev_CreateCubeTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), edge = DW8_ARG(c, 1), levels = DW8_ARG(c, 2);
    uint32_t usage = DW8_ARG(c, 3), fmt = DW8_ARG(c, 4), pool = DW8_ARG(c, 5), out = DW8_ARG(c, 6);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t tex_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_cube_texture(self, edge, levels, usage, fmt, pool, &tex_va);
        if (out) wr32(out, tex_va);
        DW8_RET_STDCALL(c, 8, hr);
        return;
    }
#endif
    (void)self;
    uint32_t eff_edge = edge ? edge : 64u;
    uint32_t eff_fmt = fmt ? fmt : 21u;
    uint32_t tex_va = alloc_d3d_res(get_cubetex_vtbl(), 0, eff_edge, eff_edge, eff_fmt);
    if (tex_va) {
        uint32_t full_m = d3d9_calc_full_mips(eff_edge, eff_edge);
        uint32_t eff_m = ((usage & 3u) == 0u) ? ((levels == 0u) ? full_m : (levels < full_m ? levels : full_m)) : 1u;
        d3d9_tex_levels_set(tex_va, eff_m);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && tex_va) {
        dw8_vk_create_cube_texture(tex_va, eff_edge, levels, usage, eff_fmt, pool);
    }
#else
    (void)levels; (void)usage; (void)pool;
#endif
    if (out) wr32(out, tex_va);
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
}
static void dev_CreateVertexBuffer(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), len = DW8_ARG(c, 1), usage = DW8_ARG(c, 2);
    uint32_t fvf = DW8_ARG(c, 3), pool = DW8_ARG(c, 4), out = DW8_ARG(c, 5);
    __atomic_fetch_add(&g_stat_vb, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t vb_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_vertex_buffer(self, len, usage, fvf, pool, &vb_va);
        if (out) wr32(out, vb_va);
        DW8_RET_STDCALL(c, 7, hr);
        return;
    }
#endif
    (void)self; (void)usage; (void)fvf; (void)pool;
    uint32_t vb_va = alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_create_buffer(vb_va, len, usage, 0);
#endif
    if (out) wr32(out, vb_va);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_CreateIndexBuffer(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), len = DW8_ARG(c, 1), usage = DW8_ARG(c, 2);
    uint32_t fmt = DW8_ARG(c, 3), pool = DW8_ARG(c, 4), out = DW8_ARG(c, 5);
    __atomic_fetch_add(&g_stat_ib, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t ib_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_index_buffer(self, len, usage, fmt, pool, &ib_va);
        if (out) wr32(out, ib_va);
        DW8_RET_STDCALL(c, 7, hr);
        return;
    }
#endif
    (void)self; (void)usage; (void)fmt; (void)pool;
    uint32_t ib_va = alloc_d3d_res(get_ibuffer_vtbl(fmt == 102u), 0, len, 1, fmt ? fmt : 101u);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_create_buffer(ib_va, len, usage, (fmt == 102u) ? 2 : 1);
#endif
    if (out) wr32(out, ib_va);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_CreateRenderTarget(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 3);
    uint32_t ms = DW8_ARG(c, 4), msq = DW8_ARG(c, 5), lockable = DW8_ARG(c, 6), out = DW8_ARG(c, 7);
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_render_target(self, w, h, fmt, ms, msq, lockable, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 9, hr);
        return;
    }
#endif
    (void)self; (void)ms; (void)msq; (void)lockable;
    uint32_t surf_va = alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_create_render_target_surface(surf_va, w, h, fmt, 0);
#endif
    if (out) wr32(out, surf_va);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateDepthStencilSurface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 3);
    uint32_t ms = DW8_ARG(c, 4), msq = DW8_ARG(c, 5), discard = DW8_ARG(c, 6), out = DW8_ARG(c, 7);
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_depth_stencil_surface(self, w, h, fmt, ms, msq, discard, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 9, hr);
        return;
    }
#endif
    (void)self; (void)ms; (void)msq; (void)discard;
    uint32_t ds_va = alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt);
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_create_render_target_surface(ds_va, w, h, fmt, 1);
#endif
    if (out) wr32(out, ds_va);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateOffscreenPlainSurface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), w = DW8_ARG(c, 1), h = DW8_ARG(c, 2);
    uint32_t fmt = DW8_ARG(c, 3), pool = DW8_ARG(c, 4), out = DW8_ARG(c, 5);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_offscreen_plain_surface(self, w, h, fmt, pool, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 7, hr);
        return;
    }
#endif
    (void)self; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_UpdateSurface(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_dev_update_surface(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_UpdateTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), src = DW8_ARG(c, 1), dst = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_update_texture(self, src, dst));
        return;
    }
#endif
    (void)self;
    if (is_valid_guest_com_va_c(src) && is_valid_guest_com_va_c(dst)) {
        uint32_t src_vtbl = rd32(src + 0x00u);
        uint32_t dst_vtbl = rd32(dst + 0x00u);
        if (g_vtbl_texture != 0u &&
            src_vtbl == g_vtbl_texture &&
            dst_vtbl == g_vtbl_texture) {
            int32_t old_spr = d3d9_glyph_tag_get(dst);
            int32_t src_spr = d3d9_glyph_tag_get(src);
            d3d9_glyph_tag_set(dst, src_spr);
            if (old_spr != src_spr) {
                d3d9_sc_scrub_destroyed_obj(dst);
            }
        } else if (g_vtbl_texture != 0u && dst_vtbl == g_vtbl_texture) {
            int32_t old_spr = d3d9_glyph_tag_get(dst);
            if (old_spr >= DW8_GLYPH_SPR_MIN && old_spr <= DW8_GLYPH_SPR_MAX) {
                d3d9_glyph_tag_scrub(dst);
                d3d9_sc_scrub_destroyed_obj(dst);
            }
        }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast() &&
            g_vtbl_texture != 0u &&
            src_vtbl == g_vtbl_texture &&
            dst_vtbl == g_vtbl_texture) {
            uint32_t sbuf = rd32(src + 0x04u), sbsz = rd32(src + 0x08u);
            uint32_t w = rd32(src + 0x0Cu), h = rd32(src + 0x10u), fmt = rd32(src + 0x14u);
            uint32_t pitch = 0u;
            uint32_t need_sz = d3d9_calc_exact_slice_bytes(fmt ? fmt : 21u, w, h, &pitch);
            if (sbuf != 0u && w > 0u && h > 0u && need_sz <= sbsz) {
                dw8_vk_upload_texture_level(dst, 0u, DW8_PTR(sbuf), pitch, w, h, fmt);
            }
        }
#endif
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetRenderTargetData(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_render_target_data(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t rt_va = DW8_ARG(c, 1), dst_va = DW8_ARG(c, 2);
        if (is_valid_guest_com_va_c(dst_va) &&
            (rt_va == g_vk_backbuf_surf_va || is_valid_guest_com_va_c(rt_va))) {
            uint32_t rt_id = vk_resolve_surface_id(rt_va, 0);
            uint32_t w = rd32(dst_va + 0x0Cu);
            uint32_t h = rd32(dst_va + 0x10u);
            uint32_t fmt = rd32(dst_va + 0x14u);
            uint32_t eff_fmt = fmt ? fmt : 21u;
            uint32_t eff_w = w ? w : 64u;
            uint32_t eff_h = h ? h : 64u;
            uint32_t pitch = 0u;
            uint32_t sz = d3d9_calc_safe_lock_bytes(eff_fmt, eff_w, eff_h, &pitch);
            uint32_t buf = rd32(dst_va + 0x04u);
            uint32_t old_sz = rd32(dst_va + 0x08u);
            if (!buf || old_sz < sz) {
                if (buf) dw8_heap_free(buf);
                buf = dw8_heap_alloc(sz, 1);
                wr32(dst_va + 0x04u, buf);
                wr32(dst_va + 0x08u, sz);
            }
            if (buf && w > 0u && h > 0u && pitch > 0u) {
                dw8_vk_get_render_target_data(rt_id, DW8_PTR(buf), pitch, w, h, eff_fmt);
            }
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_StretchRect(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 6, dw8_dxvk_dev_stretch_rect(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t s = vk_resolve_surface_id(DW8_ARG(c, 1), 0);
        uint32_t sr = DW8_ARG(c, 2);
        uint32_t d = vk_resolve_surface_id(DW8_ARG(c, 3), 0);
        uint32_t dr = DW8_ARG(c, 4);
        uint32_t flt = DW8_ARG(c, 5);
        dw8_vk_stretch_rect(s, sr ? (const int32_t *)DW8_PTR(sr) : NULL,
                            d, dr ? (const int32_t *)DW8_PTR(dr) : NULL, flt);
    }
#endif
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}
static void dev_ColorFill(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_color_fill(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t d = vk_resolve_surface_id(DW8_ARG(c, 1), 0);
        uint32_t r = DW8_ARG(c, 2);
        dw8_vk_color_fill(d, r ? (const int32_t *)DW8_PTR(r) : NULL, DW8_ARG(c, 3));
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_GetBackBuffer(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), sc = DW8_ARG(c, 1), bb = DW8_ARG(c, 2), type = DW8_ARG(c, 3), out = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_back_buffer(self, sc, bb, type, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 5, hr);
        return;
    }
#endif
    (void)sc; (void)bb; (void)type;
    if (out) {
        if (!g_vk_backbuf_surf_va) {
            uint32_t w = rd32(self + 0x0C), h = rd32(self + 0x10);
            vk_reset_surface_singletons(w, h, 21u, 75u);
        }
        __atomic_add_fetch((uint32_t *)DW8_PTR(g_vk_backbuf_surf_va + 0x18u), 1u, __ATOMIC_RELAXED);
        wr32(out, g_vk_backbuf_surf_va);
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_SetRenderTarget(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_set_render_target(self, DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
    }
#else
    uint32_t idx = DW8_ARG(c, 1), surf = DW8_ARG(c, 2);
    if (idx < 4u) {
        uint32_t old_s = g_vk_cur_rt_surf[idx];
        if (old_s != surf) {
            if (surf) d3d_com_addref_va(surf);
            g_vk_cur_rt_surf[idx] = surf;
#ifdef DW8_ENABLE_VK_ADRENO
            if (old_s) d3d_com_release_va(old_s);
#endif
        }
    }
    if (idx == 0u && !d3d9_sc_is_sb_recording()) {
        uint32_t rtw = 0u, rth = 0u;
        if (surf != 0u && surf != g_vk_backbuf_surf_va && is_valid_guest_com_va_c(surf)) {
            rtw = rd32(surf + 0x0Cu);
            rth = rd32(surf + 0x10u);
        }
        if (rtw == 0u || rth == 0u) {
            d3d9_get_active_bb_dims(self, &rtw, &rth);
        }
        g_vk_live.vp_valid = 1u;
        g_vk_live.vp_x = 0u;
        g_vk_live.vp_y = 0u;
        g_vk_live.vp_w = rtw;
        g_vk_live.vp_h = rth;
        g_vk_live.vp_minz = 0.0f;
        g_vk_live.vp_maxz = 1.0f;
    }
#ifdef DW8_ENABLE_VK_ADRENO
    if (dw8_vk_active_fast()) dw8_vk_set_render_target(idx, vk_resolve_surface_id(surf, 0));
#endif
#endif
    (void)self;
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetRenderTarget(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), idx = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_render_target(self, idx, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    if (idx < 4u && g_vk_cur_rt_surf[idx] != 0u) {
        if (out) {
            uint32_t s = g_vk_cur_rt_surf[idx];
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
            d3d_com_addref_va(s);
#endif
            wr32(out, s);
        }
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }
    if (out) wr32(out, 0u);
    DW8_RET_STDCALL(c, 3, 0x88760866u /* D3DERR_NOTFOUND */);
}
static void dev_SetDepthStencilSurface(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_set_depth_stencil_surface(DW8_ARG(c, 0), DW8_ARG(c, 1)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    uint32_t ds = DW8_ARG(c, 1);
    if (g_vk_cur_ds_surf != ds) {
        uint32_t old_ds = g_vk_cur_ds_surf;
        if (ds) d3d_com_addref_va(ds);
        g_vk_cur_ds_surf = ds;
        if (old_ds) d3d_com_release_va(old_ds);
    }
    if (dw8_vk_active_fast()) dw8_vk_set_depth_stencil(vk_resolve_surface_id(ds, 1));
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetDepthStencilSurface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t surf_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_depth_stencil_surface(self, &surf_va);
        if (out) wr32(out, surf_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#endif
    (void)self;
    if (g_vk_cur_ds_surf != 0u) {
        if (out) {
            if (is_valid_guest_com_va_c(g_vk_cur_ds_surf)) {
                __atomic_add_fetch((uint32_t *)DW8_PTR(g_vk_cur_ds_surf + 0x18u), 1u, __ATOMIC_RELAXED);
            }
            wr32(out, g_vk_cur_ds_surf);
        }
        DW8_RET_STDCALL(c, 2, DW8_S_OK);
        return;
    }
    if (out) wr32(out, 0u);
    DW8_RET_STDCALL(c, 2, 0x88760866u /* D3DERR_NOTFOUND */);
}
static void d3d9_ktgl_shared_begin_frame(uint32_t dev_va) {
#if defined(DW8_ENABLE_KTGL_HOOK) || defined(DW8_ENABLE_VK_ADRENO)
    uint32_t out_w = 3040u, out_h = 1904u;
#ifdef DW8_ENABLE_DXVK_NATIVE
    (void)dev_va;
    const char *keep_sz = getenv("DW8_DXVK_KEEP_GUEST_SIZE");
    if (keep_sz && keep_sz[0] == '1') {
        if (g_d3d9_active_bb_w > 0u && g_d3d9_active_bb_h > 0u) {
            out_w = g_d3d9_active_bb_w;
            out_h = g_d3d9_active_bb_h;
        } else {
            out_w = 1920u;
            out_h = 1200u;
        }
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    (void)dev_va;
    if (dw8_vk_active_fast()) {
        dw8_vk_telemetry_t tel;
        memset(&tel, 0, sizeof(tel));
        if (dw8_vk_get_frame_telemetry(&tel) && tel.out_width > 0u && tel.out_height > 0u) {
            out_w = tel.out_width;
            out_h = tel.out_height;
        }
    }
#else
    (void)dev_va;
#endif
    dw8_ktgl_begin_frame(out_w, out_h);
#else
    (void)dev_va;
#endif
}

static void dev_BeginScene(CPU *c) {
    d3d9_ktgl_shared_begin_frame(DW8_ARG(c, 0));
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_begin_scene(DW8_ARG(c, 0))); return; }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_begin_scene();
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void dev_EndScene(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t hr = dw8_dxvk_dev_end_scene(DW8_ARG(c, 0));
#if defined(DW8_ENABLE_KTGL_HOOK)
        dw8_ktgl_end_frame();
#endif
        DW8_RET_STDCALL(c, 1, hr);
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) dw8_vk_end_scene();
#endif
#if defined(DW8_ENABLE_KTGL_HOOK)
    dw8_ktgl_end_frame();
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void dev_Clear(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t z_bits = DW8_ARG(c, 5);
        float z = 1.0f;
        memcpy(&z, &z_bits, 4);
        DW8_RET_STDCALL(c, 7, dw8_dxvk_dev_clear(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                 DW8_ARG(c, 3), DW8_ARG(c, 4), z, DW8_ARG(c, 6)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t z_bits = DW8_ARG(c, 5);
        float z = 1.0f;
        memcpy(&z, &z_bits, 4);
        uint32_t r_va = DW8_ARG(c, 2);
        dw8_vk_clear(DW8_ARG(c, 1), r_va ? DW8_PTR(r_va) : NULL, DW8_ARG(c, 3),
                     DW8_ARG(c, 4), z, DW8_ARG(c, 6));
    }
#endif
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_SetTransform(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_set_transform(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2))); return; }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t m_va = DW8_ARG(c, 2);
        if (m_va) dw8_vk_set_transform(DW8_ARG(c, 1), (const float *)DW8_PTR(m_va));
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetTransform(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_transform(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2))); return; }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetViewport(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_set_viewport(DW8_ARG(c, 0), DW8_ARG(c, 1))); return; }
#else
    uint32_t vp = DW8_ARG(c, 1);
    if (vp) {
        uint32_t vx = rd32(vp + 0), vy = rd32(vp + 4), vw = rd32(vp + 8), vh = rd32(vp + 12);
        float minz = 0.0f, maxz = 1.0f;
        uint32_t zb0 = rd32(vp + 16), zb1 = rd32(vp + 20);
        memcpy(&minz, &zb0, 4); memcpy(&maxz, &zb1, 4);
        if (d3d9_sc_is_sb_recording()) {
            g_vk_sb_rec.vp_valid = 1u;
            g_vk_sb_rec.vp_x = vx; g_vk_sb_rec.vp_y = vy;
            g_vk_sb_rec.vp_w = vw; g_vk_sb_rec.vp_h = vh;
            g_vk_sb_rec.vp_minz = minz; g_vk_sb_rec.vp_maxz = maxz;
        } else {
            g_vk_live.vp_valid = 1u;
            g_vk_live.vp_x = vx; g_vk_live.vp_y = vy;
            g_vk_live.vp_w = vw; g_vk_live.vp_h = vh;
            g_vk_live.vp_minz = minz; g_vk_live.vp_maxz = maxz;
#ifdef DW8_ENABLE_VK_ADRENO
            if (dw8_vk_active_fast()) {
                dw8_vk_set_viewport(vx, vy, vw, vh, minz, maxz);
            }
#endif
        }
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetViewport(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), vp = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_viewport(self, vp)); return; }
#else
    if (vp) {
        if (g_vk_live.vp_valid) {
            uint32_t zb0 = 0u, zb1 = 0u;
            memcpy(&zb0, &g_vk_live.vp_minz, 4);
            memcpy(&zb1, &g_vk_live.vp_maxz, 4);
            wr32(vp + 0,  g_vk_live.vp_x);
            wr32(vp + 4,  g_vk_live.vp_y);
            wr32(vp + 8,  g_vk_live.vp_w);
            wr32(vp + 12, g_vk_live.vp_h);
            wr32(vp + 16, zb0);
            wr32(vp + 20, zb1);
        } else {
            uint32_t w = 0u, h = 0u;
            d3d9_get_active_bb_dims(self, &w, &h);
            wr32(vp + 0, 0u); wr32(vp + 4, 0u); wr32(vp + 8, w); wr32(vp + 12, h);
            wrf32(vp + 16, 0.0); wrf32(vp + 20, 1.0);
        }
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_SetRenderState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), state = DW8_ARG(c, 1), val = DW8_ARG(c, 2);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (state < 256u) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint64_t mask = 1ull << (state & 63u);
            uint32_t word = state >> 6;
            if ((g_sc.rs_valid[word] & mask) && g_sc.rs_val[state] == val) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 3, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_render_state(self, state, val);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (state < 256u) {
            g_vk_sb_rec.rs_valid[state >> 6] |= (1ull << (state & 63u));
            g_vk_sb_rec.rs_val[state] = val;
        }
    } else {
        if (state < 256u) {
            g_vk_live.rs_valid[state >> 6] |= (1ull << (state & 63u));
            g_vk_live.rs_val[state] = val;
        }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) {
            dw8_vk_set_render_state(state, val);
            if (state == 174u /* D3DRS_SCISSORTESTENABLE */) dw8_vk_set_scissor_enable(val ? 1 : 0);
        }
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.rs_valid[state >> 6] |= (1ull << (state & 63u));
            g_sc.rs_val[state] = val;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 3, hr);
}
static void dev_GetRenderState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), state = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_render_state(self, state, out)); return; }
#else
    (void)self;
    if (out && state < 256u) {
        if ((g_vk_live.rs_valid[state >> 6] >> (state & 63u)) & 1ull) {
            wr32(out, g_vk_live.rs_val[state]);
        } else {
            wr32(out, 0u);
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_CreateStateBlock(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), type = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t sb_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_state_block(self, type, &sb_va);
        if (out) wr32(out, sb_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    uint32_t sb_va = alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0);
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    if (sb_va) {
        dw8_vk_sb_t snap = g_vk_live;
        if (type == 2u /* D3DSBT_PIXELSTATE */) {
            static const uint8_t kPixelRsIds[] = {
                7, 8, 9, 14, 15, 16, 19, 20, 23, 24, 25, 26, 27, 36, 37, 38,
                52, 53, 54, 55, 56, 57, 58, 59, 60,
                128, 129, 130, 131, 132, 133, 134, 135,
                168, 171, 174, 175, 176, 185, 186, 187, 188, 189,
                190, 191, 192, 193, 194, 195,
                198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209
            };
            uint64_t pmask[4] = {0ull, 0ull, 0ull, 0ull};
            for (size_t i = 0; i < sizeof(kPixelRsIds); ++i) {
                uint32_t id = kPixelRsIds[i];
                pmask[id >> 6] |= (1ull << (id & 63u));
            }
            for (uint32_t i = 0; i < 4u; ++i) snap.rs_valid[i] &= pmask[i];
            snap.vs_valid = 0; snap.vdecl_valid = 0; snap.fvf_valid = 0;
            snap.stream_valid = 0; snap.stream_freq_valid = 0; snap.ib_valid = 0;
            snap.vp_valid = 0; snap.scissor_valid = 0; snap.clip_valid = 0;
            memset(snap.vs_cf_valid, 0, sizeof(snap.vs_cf_valid));
            snap.vs_ci_valid = 0; snap.vs_cb_valid = 0;
            for (uint32_t s = 16u; s < DW8_SC_MAX_SAMPLERS; ++s) snap.ss_valid[s] = 0u;
            snap.tex_valid = 0u;
        } else if (type == 3u /* D3DSBT_VERTEXSTATE */) {
            static const uint8_t kVertRsIds[] = {
                22, 28, 29, 34, 35, 36, 37, 38, 48,
                136, 137, 139, 140, 141, 142, 143, 145, 146, 147, 148,
                151, 152, 154, 155, 156, 157, 158, 159, 160,
                161, 162, 163, 166, 167, 170, 172, 173,
                178, 179, 180, 181, 182, 183, 184
            };
            uint64_t vmask[4] = {0ull, 0ull, 0ull, 0ull};
            for (size_t i = 0; i < sizeof(kVertRsIds); ++i) {
                uint32_t id = kVertRsIds[i];
                vmask[id >> 6] |= (1ull << (id & 63u));
            }
            for (uint32_t i = 0; i < 4u; ++i) snap.rs_valid[i] &= vmask[i];
            snap.ps_valid = 0; snap.tex_valid = 0u;
            snap.stream_valid = 0; snap.ib_valid = 0;
            snap.vp_valid = 0; snap.scissor_valid = 0; snap.clip_valid = 0;
            memset(snap.tss_valid, 0, sizeof(snap.tss_valid));
            memset(snap.ps_cf_valid, 0, sizeof(snap.ps_cf_valid));
            snap.ps_ci_valid = 0; snap.ps_cb_valid = 0;
            for (uint32_t s = 0u; s < 16u; ++s) snap.ss_valid[s] = 0u;
        }
        uint32_t slot_id = vk_sb_alloc_slot(&snap);
        wr32(sb_va + 0x1Cu, slot_id);
    }
#endif
    if (out) wr32(out, sb_va);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_BeginStateBlock(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_begin_state_block(self);
    }
#else
    (void)self;
    memset(&g_vk_sb_rec, 0, sizeof(g_vk_sb_rec));
#endif
    if (hr == DW8_S_OK) {
        d3d9_sc_set_sb_recording(1);
    }
    DW8_RET_STDCALL(c, 1, hr);
}
static void dev_EndStateBlock(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
    d3d9_sc_set_sb_recording(0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t sb_va = 0;
        uint32_t hr = dw8_dxvk_dev_end_state_block(self, &sb_va);
        if (out) wr32(out, sb_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#endif
    (void)self;
    uint32_t sb_va = alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0);
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    if (sb_va) {
        uint32_t slot_id = vk_sb_alloc_slot(&g_vk_sb_rec);
        wr32(sb_va + 0x1Cu, slot_id);
    }
#endif
    if (out) wr32(out, sb_va);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t tex_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_texture(self, stage, &tex_va);
        if (out) wr32(out, tex_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#else
    (void)self;
    if (out) {
        int slot = d3d9_sc_map_sampler(stage);
        uint32_t val = 0u;
        if (slot >= 0 && ((g_vk_live.tex_valid >> (uint32_t)slot) & 1u)) {
            val = g_vk_live.tex_va[slot];
        }
        if (val) d3d_com_addref_va(val);
        wr32(out, val);
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), tex = DW8_ARG(c, 2);
    /* L1: zero-overhead early exit before touching COM header or LUT */
    if (__builtin_expect(__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) != 0u, 0) &&
        is_valid_guest_com_va_c(tex) &&
        /* L2: COM header hot cache-line filter (2D D3DFMT_A8R8G8B8 = 21 only) */
        rd32(tex + 0x00u) == g_vtbl_texture &&
        rd32(tex + 0x14u) == 21u) {
        /* L3/L4: O(1) lock-free COM LUT, or bounded 64-probe overflow tombstone table */
        int32_t spr = d3d9_glyph_tag_get(tex);
        if (__builtin_expect(spr >= DW8_GLYPH_SPR_MIN && spr <= DW8_GLYPH_SPR_MAX, 0)) {
            tex = rp6_glyph_get_or_create_tex(self, tex, spr);
        }
    }
    int slot = d3d9_sc_map_sampler(stage);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (slot >= 0) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint32_t mask = 1u << (uint32_t)slot;
            if ((g_sc.tex_valid & mask) && g_sc.tex_va[slot] == tex) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 3, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_texture(self, stage, tex);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (slot >= 0) { g_vk_sb_rec.tex_valid |= (1u << (uint32_t)slot); g_vk_sb_rec.tex_va[slot] = tex; }
    } else {
        if (slot >= 0) { g_vk_live.tex_valid |= (1u << (uint32_t)slot); g_vk_live.tex_va[slot] = tex; }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_texture(stage, tex);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.tex_valid |= (1u << (uint32_t)slot);
            g_sc.tex_va[slot] = tex;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 3, hr);
}
static void dev_GetTextureStageState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), type = DW8_ARG(c, 2), out = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_get_texture_stage_state(self, stage, type, out)); return; }
#else
    (void)self;
    if (out && stage < 8u && type < 36u) {
        if ((g_vk_live.tss_valid[stage] >> type) & 1ull) {
            wr32(out, g_vk_live.tss_val[stage][type]);
        } else {
            wr32(out, 0u);
        }
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetTextureStageState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), type = DW8_ARG(c, 2), val = DW8_ARG(c, 3);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (stage < 8u && type < 36u) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint64_t mask = 1ull << type;
            if ((g_sc.tss_valid[stage] & mask) && g_sc.tss_val[stage][type] == val) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 4, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_texture_stage_state(self, stage, type, val);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (stage < 8u && type < 36u) {
            g_vk_sb_rec.tss_valid[stage] |= (1ull << type);
            g_vk_sb_rec.tss_val[stage][type] = val;
        }
    } else {
        if (stage < 8u && type < 36u) {
            g_vk_live.tss_valid[stage] |= (1ull << type);
            g_vk_live.tss_val[stage][type] = val;
        }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_texture_stage_state(stage, type, val);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.tss_valid[stage] |= (1ull << type);
            g_sc.tss_val[stage][type] = val;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 4, hr);
}
static void dev_GetSamplerState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), samp = DW8_ARG(c, 1), type = DW8_ARG(c, 2), out = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_get_sampler_state(self, samp, type, out)); return; }
#else
    (void)self;
    int slot = d3d9_sc_map_sampler(samp);
    if (out && slot >= 0 && type < 16u) {
        if ((g_vk_live.ss_valid[slot] >> type) & 1u) {
            wr32(out, g_vk_live.ss_val[slot][type]);
        } else {
            wr32(out, 0u);
        }
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_SetSamplerState(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), samp = DW8_ARG(c, 1), type = DW8_ARG(c, 2), val = DW8_ARG(c, 3);
    int slot = d3d9_sc_map_sampler(samp);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (slot >= 0 && type < 16u) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint16_t mask = (uint16_t)(1u << type);
            if ((g_sc.ss_valid[slot] & mask) && g_sc.ss_val[slot][type] == val) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 4, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_sampler_state(self, samp, type, val);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (slot >= 0 && type < 16u) {
            g_vk_sb_rec.ss_valid[slot] |= (uint16_t)(1u << type);
            g_vk_sb_rec.ss_val[slot][type] = val;
        }
    } else {
        if (slot >= 0 && type < 16u) {
            g_vk_live.ss_valid[slot] |= (uint16_t)(1u << type);
            g_vk_live.ss_val[slot][type] = val;
        }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_sampler_state(samp, type, val);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.ss_valid[slot] |= (uint16_t)(1u << type);
            g_sc.ss_val[slot][type] = val;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 4, hr);
}
static void dev_ValidateDevice(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_validate_device(self, out)); return; }
#endif
    (void)self;
    if (out) wr32(out, 1u);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_SetClipPlane(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), idx = DW8_ARG(c, 1), plane = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_set_clip_plane(self, idx, plane));
        return;
    }
#else
    (void)self;
    if (plane && idx < 8u) {
        if (d3d9_sc_is_sb_recording()) {
            g_vk_sb_rec.clip_valid |= (uint8_t)(1u << idx);
            memcpy(g_vk_sb_rec.clip_planes[idx], DW8_PTR(plane), 16u);
        } else {
            g_vk_live.clip_valid |= (uint8_t)(1u << idx);
            memcpy(g_vk_live.clip_planes[idx], DW8_PTR(plane), 16u);
            memcpy(g_stub_clip_planes[idx], DW8_PTR(plane), 16u);
#ifdef DW8_ENABLE_VK_ADRENO
            if (dw8_vk_active_fast() && idx < 6u) {
                dw8_vk_set_clip_plane(idx, (const float *)DW8_PTR(plane));
            }
#endif
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetClipPlane(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), idx = DW8_ARG(c, 1), plane = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_clip_plane(self, idx, plane));
        return;
    }
#else
    (void)self;
    if (plane) {
        if (idx < 8u && ((g_vk_live.clip_valid >> idx) & 1u)) {
            memcpy(DW8_PTR(plane), g_vk_live.clip_planes[idx], 16u);
        } else if (idx < 8u) {
            memcpy(DW8_PTR(plane), g_stub_clip_planes[idx], 16u);
        } else {
            memset(DW8_PTR(plane), 0, 16u);
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetScissorRect(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_set_scissor_rect(DW8_ARG(c, 0), DW8_ARG(c, 1))); return; }
#else
    uint32_t r_va = DW8_ARG(c, 1);
    if (r_va) {
        int32_t l = (int32_t)rd32(r_va + 0);
        int32_t t = (int32_t)rd32(r_va + 4);
        int32_t r = (int32_t)rd32(r_va + 8);
        int32_t b = (int32_t)rd32(r_va + 12);
        if (d3d9_sc_is_sb_recording()) {
            g_vk_sb_rec.scissor_valid = 1u;
            g_vk_sb_rec.scissor_rect[0] = l;
            g_vk_sb_rec.scissor_rect[1] = t;
            g_vk_sb_rec.scissor_rect[2] = r;
            g_vk_sb_rec.scissor_rect[3] = b;
        } else {
            g_vk_live.scissor_valid = 1u;
            g_vk_live.scissor_rect[0] = l;
            g_vk_live.scissor_rect[1] = t;
            g_vk_live.scissor_rect[2] = r;
            g_vk_live.scissor_rect[3] = b;
#ifdef DW8_ENABLE_VK_ADRENO
            if (dw8_vk_active_fast()) {
                dw8_vk_set_scissor(-1, l, t, r, b);
            }
#endif
        }
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetScissorRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), r_va = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_scissor_rect(self, r_va)); return; }
#else
    if (r_va) {
        if (g_vk_live.scissor_valid) {
            wr32(r_va + 0,  (uint32_t)g_vk_live.scissor_rect[0]);
            wr32(r_va + 4,  (uint32_t)g_vk_live.scissor_rect[1]);
            wr32(r_va + 8,  (uint32_t)g_vk_live.scissor_rect[2]);
            wr32(r_va + 12, (uint32_t)g_vk_live.scissor_rect[3]);
        } else {
            uint32_t w = 0u, h = 0u;
            d3d9_get_active_bb_dims(self, &w, &h);
            wr32(r_va + 0,  0u);
            wr32(r_va + 4,  0u);
            wr32(r_va + 8,  w);
            wr32(r_va + 12, h);
        }
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_CreateVertexDeclaration(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), elems = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
    __atomic_fetch_add(&g_stat_vdecl, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t decl_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_vertex_declaration(self, elems, &decl_va);
        if (out) wr32(out, decl_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self; (void)elems;
    uint32_t elem_cnt = 0u;
    if (elems) {
        const uint8_t *ep = (const uint8_t *)DW8_PTR(elems);
        for (uint32_t i = 0; i < 64u; ++i) {
            uint16_t stream = 0;
            memcpy(&stream, ep + i * 8u, 2);
            elem_cnt = i + 1u;
            if (stream == 0x00FFu) break;
        }
    }
    uint32_t decl_bytes = elem_cnt * 8u;
    uint32_t decl_va = alloc_d3d_res(get_shader_vtbl(), decl_bytes, decl_bytes, elem_cnt, 2u);
    if (elems && decl_bytes) {
        uint32_t dbuf = rd32(decl_va + 0x04u);
        if (dbuf) memcpy(DW8_PTR(dbuf), DW8_PTR(elems), decl_bytes);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && elems) {
        dw8_vk_create_vertex_decl(decl_va, DW8_PTR(elems), elem_cnt ? elem_cnt : 32u);
    }
#endif
    if (out) wr32(out, decl_va);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetVertexDeclaration(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), decl = DW8_ARG(c, 1);
    pthread_mutex_lock(&g_sc_mtx);
    int can_cache = d3d9_sc_ready_locked(self);
    uint64_t saved_epoch = g_sc.epoch;
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.vdecl_valid && g_sc.vdecl_va == decl) {
            g_stat_state_hits++;
            pthread_mutex_unlock(&g_sc_mtx);
            DW8_RET_STDCALL(c, 2, DW8_S_OK);
            return;
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_vertex_declaration(self, decl);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        g_vk_sb_rec.vdecl_valid = 1; g_vk_sb_rec.vdecl_va = decl; g_vk_sb_rec.fvf_valid = 0;
    } else {
        g_vk_live.vdecl_valid = 1; g_vk_live.vdecl_va = decl; g_vk_live.fvf_valid = 0;
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_vertex_decl(decl);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.vdecl_valid = 1;
            g_sc.vdecl_va    = decl;
            g_sc.fvf_valid   = 0; /* D3D9 SetVertexDeclaration overrides FVF */
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 2, hr);
}
static void dev_GetVertexDeclaration(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t decl_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_vertex_declaration(self, &decl_va);
        if (out) wr32(out, decl_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#else
    (void)self;
    if (out) {
        uint32_t va = g_vk_live.vdecl_valid ? g_vk_live.vdecl_va : 0u;
        if (va) d3d_com_addref_va(va);
        wr32(out, va);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_SetFVF(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), fvf = DW8_ARG(c, 1);
    pthread_mutex_lock(&g_sc_mtx);
    int can_cache = d3d9_sc_ready_locked(self);
    uint64_t saved_epoch = g_sc.epoch;
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.fvf_valid && g_sc.fvf_val == fvf) {
            g_stat_state_hits++;
            pthread_mutex_unlock(&g_sc_mtx);
            DW8_RET_STDCALL(c, 2, DW8_S_OK);
            return;
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_fvf(self, fvf);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        g_vk_sb_rec.fvf_valid = 1; g_vk_sb_rec.fvf_val = fvf; g_vk_sb_rec.vdecl_valid = 0;
    } else {
        g_vk_live.fvf_valid = 1; g_vk_live.fvf_val = fvf; g_vk_live.vdecl_valid = 0;
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_fvf(fvf);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.fvf_valid   = 1;
            g_sc.fvf_val     = fvf;
            g_sc.vdecl_valid = 0; /* D3D9 SetFVF replaces bound VertexDeclaration */
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 2, hr);
}
static void dev_GetFVF(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_fvf(self, out)); return; }
#else
    (void)self;
    if (out) {
        wr32(out, g_vk_live.fvf_valid ? g_vk_live.fvf_val : 0u);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_CreateVertexShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), func = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
    uint32_t n = __atomic_add_fetch(&g_stat_vs, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) {
        fprintf(stderr, "[d3d9] CreateVertexShader #%u (func=0x%08X)\n", n, func);
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t vs_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_vertex_shader(self, func, &vs_va);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        d3d9_det_register_shader_bc(vs_va, func);
#endif
        if (out) wr32(out, vs_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    uint32_t bc_dwords = 0u, bc_bytes = 0u;
    (void)bc_dwords;
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (func) {
        bc_dwords = d3d9_sm3_dword_len((const uint32_t *)DW8_PTR(func));
        bc_bytes  = bc_dwords * 4u;
    }
#endif
    uint32_t vs_va = alloc_d3d_res(get_shader_vtbl(), bc_bytes, bc_bytes, 0, 1u);
    if (func && bc_bytes) {
        uint32_t sbuf = rd32(vs_va + 0x04u);
        if (sbuf) memcpy(DW8_PTR(sbuf), DW8_PTR(func), bc_bytes);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && func && bc_dwords) {
        const uint32_t *bc = (const uint32_t *)DW8_PTR(func);
        dw8_vk_create_shader(vs_va, bc, bc_dwords, 0);
    }
#endif
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    d3d9_det_register_shader_bc(vs_va, func);
#endif
    if (out) wr32(out, vs_va);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetVertexShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), vs = DW8_ARG(c, 1);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_shader_bind) {
        dw8_det_record_shader_bind(0, d3d9_det_lookup_shader_tok(vs));
    }
#endif
    pthread_mutex_lock(&g_sc_mtx);
    int can_cache = d3d9_sc_ready_locked(self);
    uint64_t saved_epoch = g_sc.epoch;
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.vs_valid && g_sc.vs_va == vs) {
            g_stat_state_hits++;
            pthread_mutex_unlock(&g_sc_mtx);
            DW8_RET_STDCALL(c, 2, DW8_S_OK);
            return;
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_vertex_shader(self, vs);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        g_vk_sb_rec.vs_valid = 1; g_vk_sb_rec.vs_va = vs;
    } else {
        g_vk_live.vs_valid = 1; g_vk_live.vs_va = vs;
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_shader(vs, 0);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.vs_valid = 1;
            g_sc.vs_va    = vs;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 2, hr);
}
static void dev_GetVertexShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t vs_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_vertex_shader(self, &vs_va);
        if (out) wr32(out, vs_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#else
    (void)self;
    if (out) {
        uint32_t va = g_vk_live.vs_valid ? g_vk_live.vs_va : 0u;
        if (va) d3d_com_addref_va(va);
        wr32(out, va);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_CreatePixelShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), func = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
    uint32_t n = __atomic_add_fetch(&g_stat_ps, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) {
        fprintf(stderr, "[d3d9] CreatePixelShader #%u (func=0x%08X)\n", n, func);
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t ps_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_pixel_shader(self, func, &ps_va);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        d3d9_det_register_shader_bc(ps_va, func);
#endif
        if (out) wr32(out, ps_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    uint32_t bc_dwords = 0u, bc_bytes = 0u;
    (void)bc_dwords;
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (func) {
        bc_dwords = d3d9_sm3_dword_len((const uint32_t *)DW8_PTR(func));
        bc_bytes  = bc_dwords * 4u;
    }
#endif
    uint32_t ps_va = alloc_d3d_res(get_shader_vtbl(), bc_bytes, bc_bytes, 0, 1u);
    if (func && bc_bytes) {
        uint32_t sbuf = rd32(ps_va + 0x04u);
        if (sbuf) memcpy(DW8_PTR(sbuf), DW8_PTR(func), bc_bytes);
    }
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast() && func && bc_dwords) {
        const uint32_t *bc = (const uint32_t *)DW8_PTR(func);
        dw8_vk_create_shader(ps_va, bc, bc_dwords, 1);
    }
#endif
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    d3d9_det_register_shader_bc(ps_va, func);
#endif
    if (out) wr32(out, ps_va);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetPixelShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ps = DW8_ARG(c, 1);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_shader_bind) {
        dw8_det_record_shader_bind(1, d3d9_det_lookup_shader_tok(ps));
    }
#endif
    pthread_mutex_lock(&g_sc_mtx);
    int can_cache = d3d9_sc_ready_locked(self);
    uint64_t saved_epoch = g_sc.epoch;
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.ps_valid && g_sc.ps_va == ps) {
            g_stat_state_hits++;
            pthread_mutex_unlock(&g_sc_mtx);
            DW8_RET_STDCALL(c, 2, DW8_S_OK);
            return;
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_pixel_shader(self, ps);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        g_vk_sb_rec.ps_valid = 1; g_vk_sb_rec.ps_va = ps;
    } else {
        g_vk_live.ps_valid = 1; g_vk_live.ps_va = ps;
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_shader(ps, 1);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.ps_valid = 1;
            g_sc.ps_va    = ps;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 2, hr);
}
static void dev_GetPixelShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t ps_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_pixel_shader(self, &ps_va);
        if (out) wr32(out, ps_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#else
    (void)self;
    if (out) {
        uint32_t va = g_vk_live.ps_valid ? g_vk_live.ps_va : 0u;
        if (va) d3d_com_addref_va(va);
        wr32(out, va);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_SetStreamSource(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), st = DW8_ARG(c, 1), vb = DW8_ARG(c, 2), off = DW8_ARG(c, 3), stride = DW8_ARG(c, 4);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (st < 16u) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint16_t mask = (uint16_t)(1u << st);
            if ((g_sc.stream_valid & mask) &&
                g_sc.stream_vb[st] == vb &&
                g_sc.stream_off[st] == off &&
                g_sc.stream_stride[st] == stride) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 5, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_stream_source(self, st, vb, off, stride);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (st < 16u) {
            g_vk_sb_rec.stream_valid |= (uint16_t)(1u << st);
            g_vk_sb_rec.stream_vb[st] = vb; g_vk_sb_rec.stream_off[st] = off; g_vk_sb_rec.stream_stride[st] = stride;
        }
    } else {
        if (st < 16u) {
            g_vk_live.stream_valid |= (uint16_t)(1u << st);
            g_vk_live.stream_vb[st] = vb; g_vk_live.stream_off[st] = off; g_vk_live.stream_stride[st] = stride;
        }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_stream_source(st, vb, off, stride);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.stream_valid      |= (uint16_t)(1u << st);
            g_sc.stream_vb[st]      = vb;
            g_sc.stream_off[st]     = off;
            g_sc.stream_stride[st]  = stride;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 5, hr);
}
static void dev_GetStreamSource(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), st = DW8_ARG(c, 1), out_vb = DW8_ARG(c, 2), out_off = DW8_ARG(c, 3), out_str = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t vb_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_stream_source(self, st, &vb_va, out_off, out_str);
        if (out_vb) wr32(out_vb, vb_va);
        DW8_RET_STDCALL(c, 5, hr);
        return;
    }
#else
    (void)self;
    uint32_t vb = 0u, off = 0u, str = 0u;
    if (st < 16u && ((g_vk_live.stream_valid >> st) & 1u)) {
        vb  = g_vk_live.stream_vb[st];
        off = g_vk_live.stream_off[st];
        str = g_vk_live.stream_stride[st];
    }
    if (out_vb) {
        if (vb) d3d_com_addref_va(vb);
        wr32(out_vb, vb);
    }
    if (out_off) wr32(out_off, off);
    if (out_str) wr32(out_str, str);
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_SetStreamSourceFreq(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), st = DW8_ARG(c, 1), div = DW8_ARG(c, 2);
    int can_cache = 0;
    uint64_t saved_epoch = 0;
    if (st < 16u) {
        pthread_mutex_lock(&g_sc_mtx);
        can_cache = d3d9_sc_ready_locked(self);
        if (can_cache) {
            saved_epoch = g_sc.epoch;
            g_stat_state_calls++;
            uint16_t mask = (uint16_t)(1u << st);
            if ((g_sc.stream_freq_valid & mask) && g_sc.stream_freq[st] == div) {
                g_stat_state_hits++;
                pthread_mutex_unlock(&g_sc_mtx);
                DW8_RET_STDCALL(c, 3, DW8_S_OK);
                return;
            }
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_stream_source_freq(self, st, div);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        if (st < 16u) {
            g_vk_sb_rec.stream_freq_valid |= (uint16_t)(1u << st);
            g_vk_sb_rec.stream_freq[st] = div;
        }
    } else {
        if (st < 16u) {
            g_vk_live.stream_freq_valid |= (uint16_t)(1u << st);
            g_vk_live.stream_freq[st] = div;
        }
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_stream_source_freq(st, div);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.stream_freq_valid |= (uint16_t)(1u << st);
            g_sc.stream_freq[st]    = div;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 3, hr);
}
static void dev_GetStreamSourceFreq(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), st = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
    (void)self;
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    if (out) {
        uint32_t val = (st < 16u && ((g_vk_live.stream_freq_valid >> st) & 1u)) ? g_vk_live.stream_freq[st] : 1u;
        wr32(out, val);
    }
#else
    if (out) wr32(out, 1u);
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetIndices(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ib = DW8_ARG(c, 1);
    pthread_mutex_lock(&g_sc_mtx);
    int can_cache = d3d9_sc_ready_locked(self);
    uint64_t saved_epoch = g_sc.epoch;
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.ib_valid && g_sc.ib_va == ib) {
            g_stat_state_hits++;
            pthread_mutex_unlock(&g_sc_mtx);
            DW8_RET_STDCALL(c, 2, DW8_S_OK);
            return;
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_set_indices(self, ib);
    }
#else
    if (d3d9_sc_is_sb_recording()) {
        g_vk_sb_rec.ib_valid = 1; g_vk_sb_rec.ib_va = ib;
    } else {
        g_vk_live.ib_valid = 1; g_vk_live.ib_va = ib;
#ifdef DW8_ENABLE_VK_ADRENO
        if (dw8_vk_active_fast()) dw8_vk_set_indices(ib);
#endif
    }
#endif
    if (can_cache && hr == DW8_S_OK) {
        pthread_mutex_lock(&g_sc_mtx);
        if (d3d9_sc_ready_locked(self) && g_sc.epoch == saved_epoch) {
            g_sc.ib_valid = 1;
            g_sc.ib_va    = ib;
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    DW8_RET_STDCALL(c, 2, hr);
}
static void dev_GetIndices(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), out = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t ib_va = 0;
        uint32_t hr = dw8_dxvk_dev_get_indices(self, &ib_va);
        if (out) wr32(out, ib_va);
        DW8_RET_STDCALL(c, 2, hr);
        return;
    }
#else
    (void)self;
    if (out) {
        uint32_t va = g_vk_live.ib_valid ? g_vk_live.ib_va : 0u;
        if (va) d3d_com_addref_va(va);
        wr32(out, va);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dev_CreateQuery(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), type = DW8_ARG(c, 1), out = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t q_va = 0;
        uint32_t hr = dw8_dxvk_dev_create_query(self, type, out ? &q_va : NULL);
        if (out) wr32(out, q_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self; (void)type;
    if (out) wr32(out, alloc_d3d_res(get_query_vtbl(), 0, 0, 0, 0));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void dev_DrawPrimitive(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_draw) {
        dw8_det_record_draw(DW8_ARG(c, 1), DW8_ARG(c, 3));
    }
#endif
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_draw_primitive(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        dw8_vk_draw_primitive(DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3));
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_DrawIndexedPrimitive(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_draw) {
        dw8_det_record_draw(DW8_ARG(c, 1), DW8_ARG(c, 6));
    }
#endif
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 7, dw8_dxvk_dev_draw_indexed_primitive(DW8_ARG(c, 0), DW8_ARG(c, 1), (int32_t)DW8_ARG(c, 2),
                                                                  DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        dw8_vk_draw_indexed_primitive(DW8_ARG(c, 1), (int32_t)DW8_ARG(c, 2),
                                      DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6));
    }
#endif
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_DrawPrimitiveUP(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_draw) {
        dw8_det_record_draw(DW8_ARG(c, 1), DW8_ARG(c, 2));
    }
#endif
    /* Per D3D9 spec, DrawPrimitiveUP resets StreamSource[0] to NULL */
    pthread_mutex_lock(&g_sc_mtx);
    g_sc.stream_valid &= (uint16_t)~1u;
    g_sc.epoch++;
    pthread_mutex_unlock(&g_sc_mtx);
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    g_vk_live.stream_valid |= 1u;
    g_vk_live.stream_vb[0] = 0u;
    g_vk_live.stream_off[0] = 0u;
    g_vk_live.stream_stride[0] = 0u;
#endif
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_dev_draw_primitive_up(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t ptr_va = DW8_ARG(c, 3);
        dw8_vk_draw_primitive_up(DW8_ARG(c, 1), DW8_ARG(c, 2),
                                 ptr_va ? DW8_PTR(ptr_va) : NULL, DW8_ARG(c, 4));
    }
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_DrawIndexedPrimitiveUP(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_record_draw) {
        dw8_det_record_draw(DW8_ARG(c, 1), DW8_ARG(c, 4));
    }
#endif
    /* Per D3D9 spec, DrawIndexedPrimitiveUP resets StreamSource[0] and Indices to NULL */
    pthread_mutex_lock(&g_sc_mtx);
    g_sc.stream_valid &= (uint16_t)~1u;
    g_sc.ib_valid = 0;
    g_sc.epoch++;
    pthread_mutex_unlock(&g_sc_mtx);
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    g_vk_live.stream_valid |= 1u;
    g_vk_live.stream_vb[0] = 0u;
    g_vk_live.stream_off[0] = 0u;
    g_vk_live.stream_stride[0] = 0u;
    g_vk_live.ib_valid = 1u;
    g_vk_live.ib_va = 0u;
#endif
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 9, dw8_dxvk_dev_draw_indexed_primitive_up(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3),
                                                                     DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6), DW8_ARG(c, 7), DW8_ARG(c, 8)));
        return;
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        uint32_t idx_va = DW8_ARG(c, 5), vtx_va = DW8_ARG(c, 7);
        dw8_vk_draw_indexed_primitive_up(DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4),
                                         idx_va ? DW8_PTR(idx_va) : NULL, DW8_ARG(c, 6),
                                         vtx_va ? DW8_PTR(vtx_va) : NULL, DW8_ARG(c, 8));
    }
#endif
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}

static void dev_Present(CPU *c) {
    uint32_t frame = __atomic_add_fetch(&g_d3d9_frames, 1u, __ATOMIC_RELAXED);
    uint32_t fdraws = __atomic_exchange_n(&g_draws_this_frame, 0u, __ATOMIC_RELAXED);
    g_stat_draws += fdraws;
    g_last_frame_draws = fdraws;
    if (fdraws > g_peak_frame_draws) {
        g_peak_frame_draws = fdraws;
        g_peak_frame_num   = frame;
    }
    if (!g_frame_csv_inited) {
        g_frame_csv_inited = 1;
        const char *csv_path = getenv("DW8_FRAME_STATS_CSV");
        if (csv_path && csv_path[0]) {
            g_frame_csv = fopen(csv_path, "w");
            if (g_frame_csv) {
                fprintf(g_frame_csv, "frame,fdraws,wall_us,cpu_us,present_us\n");
                atexit(dw8_frame_csv_close);
                g_prev_wall_ns = dw8_now_ns(CLOCK_MONOTONIC);
                g_prev_cpu_ns  = dw8_now_ns(CLOCK_THREAD_CPUTIME_ID);
            }
        }
    }
    uint64_t t_pre_wall = 0, t_pre_cpu = 0;
    if (g_frame_csv) {
        t_pre_wall = dw8_now_ns(CLOCK_MONOTONIC);
        t_pre_cpu  = dw8_now_ns(CLOCK_THREAD_CPUTIME_ID);
    }
    dw8_input_script_tick(frame);
    uint32_t hr = DW8_S_OK;
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        hr = dw8_dxvk_dev_present(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4), frame);
    }
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_vk_active_fast()) {
        dw8_vk_present_frame(DW8_ARG(c, 1), DW8_ARG(c, 2), frame);
    }
#endif
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled()) {
        if (dw8_det_k32_wait_workers_quiescent) {
            dw8_det_k32_wait_workers_quiescent();
        }
        if (dw8_faudio_det_pump_frame) {
            dw8_faudio_det_pump_frame(DW8_DET_FAUDIO_SAMPLES_PER_FRAME);
        }
        if (dw8_det_k32_wait_workers_quiescent) {
            dw8_det_k32_wait_workers_quiescent();
        }
        uint32_t det_world_state = dw8_probe_current_state ? (uint32_t)dw8_probe_current_state(NULL) : 0u;
        if (dw8_det_on_present) {
            dw8_det_on_present(det_world_state, fdraws, g_stat_ib, NULL);
        }
        if (!(g_d3d9_max_frames > 0 && frame >= g_d3d9_max_frames)) {
            if (dw8_det_k32_on_frame_advance && dw8_det_get_frame_idx) {
                dw8_det_k32_on_frame_advance(dw8_det_get_frame_idx());
            }
        }
    }
#endif
    if (g_frame_csv) {
        uint64_t t_post_wall = dw8_now_ns(CLOCK_MONOTONIC);
        uint64_t t_post_cpu  = dw8_now_ns(CLOCK_THREAD_CPUTIME_ID);
        uint64_t wall_us    = (t_post_wall - g_prev_wall_ns) / 1000ull;
        uint64_t cpu_us     = (t_post_cpu  - g_prev_cpu_ns)  / 1000ull;
        uint64_t present_us = (t_post_wall - t_pre_wall)     / 1000ull;
        (void)t_pre_cpu;
        fprintf(g_frame_csv, "%u,%u,%llu,%llu,%llu\n",
                frame, fdraws,
                (unsigned long long)wall_us,
                (unsigned long long)cpu_us,
                (unsigned long long)present_us);
        g_prev_wall_ns = t_post_wall;
        g_prev_cpu_ns  = t_post_cpu;
    }
    if (frame <= 10 || (frame % 60) == 0 || (g_d3d9_max_frames && frame >= g_d3d9_max_frames)) {
        fprintf(stderr, "[d3d9] IDirect3DDevice9::Present() frame #%u (fdraws=%u total_draws=%u tex=%u vb=%u ib=%u vs=%u ps=%u)\n",
                frame, fdraws, g_stat_draws, g_stat_tex, g_stat_vb, g_stat_ib, g_stat_vs, g_stat_ps);
    }
    if (g_d3d9_max_frames > 0 && frame >= g_d3d9_max_frames) {
        dw8_frame_csv_close();
        dw8_d3d9_print_stats();
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
        if (dw8_vk_active_fast()) {
            if (dw8_dshow_register_frame_upload_cb) {
                dw8_dshow_register_frame_upload_cb(NULL);
            }
            const char *save_dir = getenv("DW8_VK_SAVE_PREWARM_DIR");
            if (save_dir && save_dir[0]) {
                fprintf(stderr, "[vk_adreno] Saving harvested prewarm cache -> %s\n", save_dir);
                dw8_vk_save_prewarm_caches(save_dir);
            }
            dw8_vk_shutdown();
        }
#endif
        fprintf(stderr, "[host] Reached --max-frames %u cleanly; exiting with code 0.\n", g_d3d9_max_frames);
        fflush(stderr);
        dw8_win32_exit_process_now(0);
    }
    DW8_RET_STDCALL(c, 5, hr);
}

static uint32_t get_device_vtbl(void) {
    if (g_vtbl_device) return g_vtbl_device;
    static const char *const names[119] = {
        "QueryInterface", "AddRef", "Release", "TestCooperativeLevel",
        "GetAvailableTextureMem", "EvictManagedResources", "GetDirect3D", "GetDeviceCaps",
        "GetDisplayMode", "GetCreationParameters", "SetCursorProperties", "SetCursorPosition",
        "ShowCursor", "CreateAdditionalSwapChain", "GetSwapChain", "GetNumberOfSwapChains",
        "Reset", "Present", "GetBackBuffer", "GetRasterStatus",
        "SetDialogBoxMode", "SetGammaRamp", "GetGammaRamp", "CreateTexture",
        "CreateVolumeTexture", "CreateCubeTexture", "CreateVertexBuffer", "CreateIndexBuffer",
        "CreateRenderTarget", "CreateDepthStencilSurface", "UpdateSurface", "UpdateTexture",
        "GetRenderTargetData", "GetFrontBufferData", "StretchRect", "ColorFill",
        "CreateOffscreenPlainSurface", "SetRenderTarget", "GetRenderTarget", "SetDepthStencilSurface",
        "GetDepthStencilSurface", "BeginScene", "EndScene", "Clear",
        "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport",
        "GetViewport", "SetMaterial", "GetMaterial", "SetLight",
        "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane",
        "GetClipPlane", "SetRenderState", "GetRenderState", "CreateStateBlock",
        "BeginStateBlock", "EndStateBlock", "SetClipStatus", "GetClipStatus",
        "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState",
        "GetSamplerState", "SetSamplerState", "ValidateDevice", "SetPaletteEntries",
        "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette", "SetScissorRect",
        "GetScissorRect", "SetSoftwareVertexProcessing", "GetSoftwareVertexProcessing", "SetNPatchMode",
        "GetNPatchMode", "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP",
        "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexDeclaration", "SetVertexDeclaration",
        "GetVertexDeclaration", "SetFVF", "GetFVF", "CreateVertexShader",
        "SetVertexShader", "GetVertexShader", "SetVertexShaderConstantF", "GetVertexShaderConstantF",
        "SetVertexShaderConstantI", "GetVertexShaderConstantI", "SetVertexShaderConstantB", "GetVertexShaderConstantB",
        "SetStreamSource", "GetStreamSource", "SetStreamSourceFreq", "GetStreamSourceFreq",
        "SetIndices", "GetIndices", "CreatePixelShader", "SetPixelShader",
        "GetPixelShader", "SetPixelShaderConstantF", "GetPixelShaderConstantF", "SetPixelShaderConstantI",
        "GetPixelShaderConstantI", "SetPixelShaderConstantB", "GetPixelShaderConstantB", "DrawRectPatch",
        "DrawTriPatch", "DeletePatch", "CreateQuery"
    };
    static const dw8_shim_fn fns[119] = {
        d3d_unknown_qi,                 /* 0   QueryInterface(3) */
        d3d_unknown_addref,             /* 1   AddRef(1) */
        d3d_unknown_release,            /* 2   Release(1) */
        dev_TestCooperativeLevel,       /* 3   TestCooperativeLevel(1) */
        dev_GetAvailableTextureMem,     /* 4   GetAvailableTextureMem(1) */
        dev_EvictManagedResources,      /* 5   EvictManagedResources(1) */
        dev_GetDirect3D,                /* 6   GetDirect3D(2) */
        dev_GetDeviceCaps,              /* 7   GetDeviceCaps(2) */
        dev_GetDisplayMode,             /* 8   GetDisplayMode(3) */
        dev_GetCreationParameters,      /* 9   GetCreationParameters(2) */
        d3d_dev_set_cursor_props,       /* 10  SetCursorProperties(4) */
        d3d_dev_set_cursor_pos,         /* 11  SetCursorPosition(4) */
        d3d_dev_show_cursor,            /* 12  ShowCursor(2) */
        d3d_dev_create_swapchain,       /* 13  CreateAdditionalSwapChain(3) */
        d3d_dev_get_swapchain,          /* 14  GetSwapChain(3) */
        d3d_dev_get_num_swapchains,     /* 15  GetNumberOfSwapChains(1) */
        dev_Reset,                      /* 16  Reset(2) */
        dev_Present,                    /* 17  Present(5) */
        dev_GetBackBuffer,              /* 18  GetBackBuffer(5) */
        d3d_dev_get_raster_status,      /* 19  GetRasterStatus(3) */
        d3d_dev_set_dialog_mode,        /* 20  SetDialogBoxMode(2) */
        dev_SetGammaRamp,               /* 21  SetGammaRamp(4) */
        dev_GetGammaRamp,               /* 22  GetGammaRamp(3) */
        dev_CreateTexture,              /* 23  CreateTexture(9) */
        dev_CreateVolumeTexture,        /* 24  CreateVolumeTexture(10) */
        dev_CreateCubeTexture,          /* 25  CreateCubeTexture(8) */
        dev_CreateVertexBuffer,         /* 26  CreateVertexBuffer(7) */
        dev_CreateIndexBuffer,          /* 27  CreateIndexBuffer(7) */
        dev_CreateRenderTarget,         /* 28  CreateRenderTarget(9) */
        dev_CreateDepthStencilSurface,  /* 29  CreateDepthStencilSurface(9) */
        dev_UpdateSurface,              /* 30  UpdateSurface(5) */
        dev_UpdateTexture,              /* 31  UpdateTexture(3) */
        dev_GetRenderTargetData,        /* 32  GetRenderTargetData(3) */
        d3d_dev_get_frontbuf_data,      /* 33  GetFrontBufferData(3) */
        dev_StretchRect,                /* 34  StretchRect(6) */
        dev_ColorFill,                  /* 35  ColorFill(4) */
        dev_CreateOffscreenPlainSurface,/* 36  CreateOffscreenPlainSurface(7) */
        dev_SetRenderTarget,            /* 37  SetRenderTarget(3) */
        dev_GetRenderTarget,            /* 38  GetRenderTarget(3) */
        dev_SetDepthStencilSurface,     /* 39  SetDepthStencilSurface(2) */
        dev_GetDepthStencilSurface,     /* 40  GetDepthStencilSurface(2) */
        dev_BeginScene,                 /* 41  BeginScene(1) */
        dev_EndScene,                   /* 42  EndScene(1) */
        dev_Clear,                      /* 43  Clear(7) */
        dev_SetTransform,               /* 44  SetTransform(3) */
        dev_GetTransform,               /* 45  GetTransform(3) */
        d3d_dev_mul_transform,          /* 46  MultiplyTransform(3) */
        dev_SetViewport,                /* 47  SetViewport(2) */
        dev_GetViewport,                /* 48  GetViewport(2) */
        d3d_dev_set_material,           /* 49  SetMaterial(2) */
        d3d_dev_get_material,           /* 50  GetMaterial(2) */
        d3d_dev_set_light,              /* 51  SetLight(3) */
        d3d_dev_get_light,              /* 52  GetLight(3) */
        d3d_dev_light_enable,           /* 53  LightEnable(3) */
        d3d_dev_get_light_enable,       /* 54  GetLightEnable(3) */
        dev_SetClipPlane,               /* 55  SetClipPlane(3) */
        dev_GetClipPlane,               /* 56  GetClipPlane(3) */
        dev_SetRenderState,             /* 57  SetRenderState(3) */
        dev_GetRenderState,             /* 58  GetRenderState(3) */
        dev_CreateStateBlock,           /* 59  CreateStateBlock(3) */
        dev_BeginStateBlock,            /* 60  BeginStateBlock(1) */
        dev_EndStateBlock,              /* 61  EndStateBlock(2) */
        d3d_dev_set_clip_status,        /* 62  SetClipStatus(2) */
        d3d_dev_get_clip_status,        /* 63  GetClipStatus(2) */
        dev_GetTexture,                 /* 64  GetTexture(3) */
        dev_SetTexture,                 /* 65  SetTexture(3) */
        dev_GetTextureStageState,       /* 66  GetTextureStageState(4) */
        dev_SetTextureStageState,       /* 67  SetTextureStageState(4) */
        dev_GetSamplerState,            /* 68  GetSamplerState(4) */
        dev_SetSamplerState,            /* 69  SetSamplerState(4) */
        dev_ValidateDevice,             /* 70  ValidateDevice(2) */
        d3d_dev_set_pal_entries,        /* 71  SetPaletteEntries(3) */
        d3d_dev_get_pal_entries,        /* 72  GetPaletteEntries(3) */
        d3d_dev_set_cur_tex_pal,        /* 73  SetCurrentTexturePalette(2) */
        d3d_dev_get_cur_tex_pal,        /* 74  GetCurrentTexturePalette(2) */
        dev_SetScissorRect,             /* 75  SetScissorRect(2) */
        dev_GetScissorRect,             /* 76  GetScissorRect(2) */
        d3d_dev_set_sw_vp,              /* 77  SetSoftwareVertexProcessing(2) */
        d3d_dev_get_sw_vp,              /* 78  GetSoftwareVertexProcessing(1) */
        d3d_dev_set_npatch_mode,        /* 79  SetNPatchMode(2) */
        d3d_dev_get_npatch_mode,        /* 80  GetNPatchMode(1) */
        dev_DrawPrimitive,              /* 81  DrawPrimitive(4) */
        dev_DrawIndexedPrimitive,       /* 82  DrawIndexedPrimitive(7) */
        dev_DrawPrimitiveUP,            /* 83  DrawPrimitiveUP(5) */
        dev_DrawIndexedPrimitiveUP,     /* 84  DrawIndexedPrimitiveUP(9) */
        d3d_dev_process_verts,          /* 85  ProcessVertices(7) */
        dev_CreateVertexDeclaration,    /* 86  CreateVertexDeclaration(3) */
        dev_SetVertexDeclaration,       /* 87  SetVertexDeclaration(2) */
        dev_GetVertexDeclaration,       /* 88  GetVertexDeclaration(2) */
        dev_SetFVF,                     /* 89  SetFVF(2) */
        dev_GetFVF,                     /* 90  GetFVF(2) */
        dev_CreateVertexShader,         /* 91  CreateVertexShader(3) */
        dev_SetVertexShader,            /* 92  SetVertexShader(2) */
        dev_GetVertexShader,            /* 93  GetVertexShader(2) */
        dev_SetVSConstF,                /* 94  SetVertexShaderConstantF(4) */
        dev_GetVSConstF,                /* 95  GetVertexShaderConstantF(4) */
        dev_SetVSConstI,                /* 96  SetVertexShaderConstantI(4) */
        dev_GetVSConstI,                /* 97  GetVertexShaderConstantI(4) */
        dev_SetVSConstB,                /* 98  SetVertexShaderConstantB(4) */
        dev_GetVSConstB,                /* 99  GetVertexShaderConstantB(4) */
        dev_SetStreamSource,            /* 100 SetStreamSource(5) */
        dev_GetStreamSource,            /* 101 GetStreamSource(5) */
        dev_SetStreamSourceFreq,        /* 102 SetStreamSourceFreq(3) */
        dev_GetStreamSourceFreq,        /* 103 GetStreamSourceFreq(3) */
        dev_SetIndices,                 /* 104 SetIndices(2) */
        dev_GetIndices,                 /* 105 GetIndices(2) */
        dev_CreatePixelShader,          /* 106 CreatePixelShader(3) */
        dev_SetPixelShader,             /* 107 SetPixelShader(2) */
        dev_GetPixelShader,             /* 108 GetPixelShader(2) */
        dev_SetPSConstF,                /* 109 SetPixelShaderConstantF(4) */
        dev_GetPSConstF,                /* 110 GetPixelShaderConstantF(4) */
        dev_SetPSConstI,                /* 111 SetPixelShaderConstantI(4) */
        dev_GetPSConstI,                /* 112 GetPixelShaderConstantI(4) */
        dev_SetPSConstB,                /* 113 SetPixelShaderConstantB(4) */
        dev_GetPSConstB,                /* 114 GetPixelShaderConstantB(4) */
        d3d_dev_draw_rect_patch,        /* 115 DrawRectPatch(4) */
        d3d_dev_draw_tri_patch,         /* 116 DrawTriPatch(4) */
        d3d_dev_delete_patch,           /* 117 DeletePatch(2) */
        dev_CreateQuery,                /* 118 CreateQuery(3) */
    };
    g_vtbl_device = dw8_com_build_vtable("IDirect3DDevice9", names, fns, 119);
    return g_vtbl_device;
}

/* ============================================================================
 * Shared D3DCAPS9 filler (stub fallback)
 * ============================================================================ */
static void fill_d3dcaps9(uint32_t caps_va) {
    if (!caps_va) return;
    memset(DW8_PTR(caps_va), 0, 304);
    wr32(caps_va + 0x000u, 1u);          /* DeviceType = D3DDEVTYPE_HAL */
    wr32(caps_va + 0x004u, 0u);          /* AdapterOrdinal = 0 */
    wr32(caps_va + 0x008u, 0x00020000u); /* Caps */
    wr32(caps_va + 0x00Cu, 0x20020000u); /* Caps2 */
    wr32(caps_va + 0x010u, 0x000003A0u); /* Caps3 */
    wr32(caps_va + 0x014u, 0x80000001u); /* PresentationIntervals */
    wr32(caps_va + 0x018u, 0x00000001u); /* CursorCaps */
    wr32(caps_va + 0x01Cu, 0x001BBEF0u); /* DevCaps */
    wr32(caps_va + 0x020u, 0x002FCCF2u); /* PrimitiveMiscCaps */
    wr32(caps_va + 0x024u, 0x07732191u); /* RasterCaps */
    wr32(caps_va + 0x028u, 0x000000FFu); /* ZCmpCaps */
    wr32(caps_va + 0x02Cu, 0x00003FFFu); /* SrcBlendCaps */
    wr32(caps_va + 0x030u, 0x00003FFFu); /* DestBlendCaps */
    wr32(caps_va + 0x034u, 0x000000FFu); /* AlphaCmpCaps */
    wr32(caps_va + 0x038u, 0x00084208u); /* ShadeCaps */
    wr32(caps_va + 0x03Cu, 0x0001EC45u); /* TextureCaps */
    wr32(caps_va + 0x040u, 0x07030700u); /* TextureFilterCaps (MAGF+MINF ANISOTROPIC) */
    wr32(caps_va + 0x044u, 0x07030700u); /* CubeTextureFilterCaps (MAGF+MINF ANISOTROPIC) */
    wr32(caps_va + 0x048u, 0x03030700u); /* VolumeTextureFilterCaps */
    wr32(caps_va + 0x04Cu, 0x0000003Fu); /* TextureAddressCaps */
    wr32(caps_va + 0x050u, 0x0000003Fu); /* VolumeTextureAddressCaps */
    wr32(caps_va + 0x054u, 0x0000001Fu); /* LineCaps */
    wr32(caps_va + 0x058u, 8192u);       /* MaxTextureWidth */
    wr32(caps_va + 0x05Cu, 8192u);       /* MaxTextureHeight */
    wr32(caps_va + 0x060u, 2048u);       /* MaxVolumeExtent */
    wr32(caps_va + 0x064u, 8192u);       /* MaxTextureRepeat */
    wr32(caps_va + 0x068u, 8192u);       /* MaxTextureAspectRatio */
    wr32(caps_va + 0x06Cu, 16u);         /* MaxAnisotropy */
    wr32(caps_va + 0x070u, 0x4CBEBC20u); /* MaxVertexW = 1e8f */
    wr32(caps_va + 0x074u, 0xCCBEBC20u); /* GuardBandLeft = -1e8f */
    wr32(caps_va + 0x078u, 0xCCBEBC20u); /* GuardBandTop = -1e8f */
    wr32(caps_va + 0x07Cu, 0x4CBEBC20u); /* GuardBandRight = 1e8f */
    wr32(caps_va + 0x080u, 0xCCBEBC20u); /* GuardBandBottom = -1e8f */
    wr32(caps_va + 0x084u, 0u);          /* ExtentsAdjust = 0.0f */
    wr32(caps_va + 0x088u, 0x000001FFu); /* StencilCaps */
    wr32(caps_va + 0x08Cu, 0x00180008u); /* FVFCaps */
    wr32(caps_va + 0x090u, 0x03FFFFFFu); /* TextureOpCaps */
    wr32(caps_va + 0x094u, 8u);          /* MaxTextureBlendStages */
    wr32(caps_va + 0x098u, 8u);          /* MaxSimultaneousTextures */
    wr32(caps_va + 0x09Cu, 0x0000017Bu); /* VertexProcessingCaps */
    wr32(caps_va + 0x0A0u, 8u);          /* MaxActiveLights */
    wr32(caps_va + 0x0A4u, 6u);          /* MaxUserClipPlanes */
    wr32(caps_va + 0x0A8u, 4u);          /* MaxVertexBlendMatrices */
    wr32(caps_va + 0x0ACu, 255u);        /* MaxVertexBlendMatrixIndex */
    wr32(caps_va + 0x0B0u, 0x44000000u); /* MaxPointSize = 512.0f */
    wr32(caps_va + 0x0B4u, 0x00FFFFFFu); /* MaxPrimitiveCount */
    wr32(caps_va + 0x0B8u, 0x00FFFFFFu); /* MaxVertexIndex */
    wr32(caps_va + 0x0BCu, 16u);         /* MaxStreams */
    wr32(caps_va + 0x0C0u, 255u);        /* MaxStreamStride */
    wr32(caps_va + 0x0C4u, 0xFFFE0300u); /* VertexShaderVersion = vs_3_0 */
    wr32(caps_va + 0x0C8u, 256u);        /* MaxVertexShaderConst */
    wr32(caps_va + 0x0CCu, 0xFFFF0300u); /* PixelShaderVersion = ps_3_0 */
    wr32(caps_va + 0x0D0u, 0x477FFF00u); /* PixelShader1xMaxValue = 65535.0f */
    wr32(caps_va + 0x0D4u, 0x00000051u); /* DevCaps2 */
    wr32(caps_va + 0x0D8u, 0x3F800000u); /* MaxNpatchTessellationLevel = 1.0f */
    wr32(caps_va + 0x0E8u, 1u);          /* NumberOfAdaptersInGroup */
    wr32(caps_va + 0x0ECu, 0x000003FFu); /* DeclTypes */
    wr32(caps_va + 0x0F0u, 4u);          /* NumSimultaneousRTs */
    wr32(caps_va + 0x0F4u, 0x03000300u); /* StretchRectFilterCaps */
    wr32(caps_va + 0x0F8u, 1u);          /* VS20Caps.Caps */
    wr32(caps_va + 0x0FCu, 24u);         /* VS20Caps.DynamicFlowControlDepth */
    wr32(caps_va + 0x100u, 32u);         /* VS20Caps.NumTemps */
    wr32(caps_va + 0x104u, 4u);          /* VS20Caps.StaticFlowControlDepth */
    wr32(caps_va + 0x108u, 0x1Fu);       /* PS20Caps.Caps */
    wr32(caps_va + 0x10Cu, 24u);         /* PS20Caps.DynamicFlowControlDepth */
    wr32(caps_va + 0x110u, 32u);         /* PS20Caps.NumTemps */
    wr32(caps_va + 0x114u, 4u);          /* PS20Caps.StaticFlowControlDepth */
    wr32(caps_va + 0x118u, 512u);        /* PS20Caps.NumInstructionSlots */
    wr32(caps_va + 0x11Cu, 0x03030700u); /* VertexTextureFilterCaps */
    wr32(caps_va + 0x120u, 65535u);      /* MaxVShaderInstructionsExecuted */
    wr32(caps_va + 0x124u, 65535u);      /* MaxPShaderInstructionsExecuted */
    wr32(caps_va + 0x128u, 32768u);      /* MaxVertexShader30InstructionSlots */
    wr32(caps_va + 0x12Cu, 32768u);      /* MaxPixelShader30InstructionSlots */
}

static void dev_GetDeviceCaps(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_device_caps(DW8_ARG(c, 0), DW8_ARG(c, 1)));
        return;
    }
#endif
    fill_d3dcaps9(DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* ============================================================================
 * IDirect3D9 (17 vtable slots)
 * ============================================================================ */
static void d3d9_GetAdapterCount(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_d3d9_get_adapter_count(DW8_ARG(c, 0))); return; }
#endif
    DW8_RET_STDCALL(c, 1, 1u);
}

static void d3d9_GetAdapterIdentifier(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), adapter = DW8_ARG(c, 1), flags = DW8_ARG(c, 2), id_va = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_d3d9_get_adapter_identifier(self, adapter, flags, id_va));
        return;
    }
#endif
    (void)self; (void)adapter; (void)flags;
    if (id_va) {
        memset(DW8_PTR(id_va), 0, 1100);
        snprintf((char *)DW8_PTR(id_va + 0),   512, "dw8-recomp-d3d9");
        snprintf((char *)DW8_PTR(id_va + 512), 512, "DW8 Recomp Virtual GPU");
        wr32(id_va + 1064, 0x10DEu); /* VendorId */
        wr32(id_va + 1068, 0x1234u); /* DeviceId */
    }
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static const struct { uint32_t w; uint32_t h; } kShimStdModes[11] = {
    {640, 480}, {800, 600}, {1024, 768}, {1280, 720},
    {1280, 768}, {1280, 960}, {1280, 1024}, {1600, 900},
    {1600, 1200}, {1920, 1080}, {1920, 1200},
};

static void d3d9_GetAdapterModeCount(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_d3d9_get_adapter_mode_count(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 3, 11u);
}

static void d3d9_EnumAdapterModes(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), adapter = DW8_ARG(c, 1), fmt = DW8_ARG(c, 2), mode = DW8_ARG(c, 3), pmode = DW8_ARG(c, 4);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_d3d9_enum_adapter_modes(self, adapter, fmt, mode, pmode));
        return;
    }
#endif
    (void)self; (void)adapter;
    if (mode >= 11u) {
        DW8_RET_STDCALL(c, 5, 0x8876086Cu); /* D3DERR_INVALIDCALL */
        return;
    }
    if (pmode) {
        wr32(pmode + 0,  kShimStdModes[mode].w);
        wr32(pmode + 4,  kShimStdModes[mode].h);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, fmt ? fmt : 22u); /* D3DFMT_X8R8G8B8 */
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void d3d9_GetAdapterDisplayMode(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), adapter = DW8_ARG(c, 1), pmode = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_d3d9_get_adapter_display_mode(self, adapter, pmode));
        return;
    }
#endif
    (void)self; (void)adapter;
    if (pmode) {
        uint32_t w = 0u, h = 0u;
        d3d9_get_active_bb_dims(0u, &w, &h);
        wr32(pmode + 0,  w);
        wr32(pmode + 4,  h);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, 22u); /* D3DFMT_X8R8G8B8 */
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void d3d9_CheckDeviceType(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 6, dw8_dxvk_d3d9_check_device_type(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                              DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}

static void d3d9_CheckDeviceFormat(CPU *c) {
    uint32_t usage = DW8_ARG(c, 4);
    uint32_t check_fmt = DW8_ARG(c, 6);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 7, dw8_dxvk_d3d9_check_device_format(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                                DW8_ARG(c, 3), usage, DW8_ARG(c, 5), check_fmt));
        return;
    }
#endif
    const dw8_d3d9_fmt_info_t *finfo = dw8_d3d9_fmt_lookup(check_fmt);
    int is_ib_fmt = (check_fmt == 101u || check_fmt == 102u);
    if (!finfo && !is_ib_fmt) {
        DW8_RET_STDCALL(c, 7, 0x8876086Au /* D3DERR_NOTAVAILABLE */);
        return;
    }
    int is_depth = finfo ? (int)finfo->is_depth : 0;
    int is_float = (check_fmt >= 111u && check_fmt <= 116u);
    int is_dxt   = finfo ? (int)finfo->is_bc : 0;
    int is_null  = (check_fmt == DW8_D3DFMT_NULL);
    if ((usage & 0x00050000u /* D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE */) &&
        (is_float || is_depth || is_null)) {
        DW8_RET_STDCALL(c, 7, 0x8876086Au /* D3DERR_NOTAVAILABLE */);
        return;
    }
    if ((usage & 2u /* D3DUSAGE_DEPTHSTENCIL */) && !is_depth) {
        DW8_RET_STDCALL(c, 7, 0x8876086Au /* D3DERR_NOTAVAILABLE */);
        return;
    }
    if ((usage & 1u /* D3DUSAGE_RENDERTARGET */) && (is_dxt || (is_depth && check_fmt != 0x5A544E49u))) {
        DW8_RET_STDCALL(c, 7, 0x8876086Au /* D3DERR_NOTAVAILABLE */);
        return;
    }
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}

static void d3d9_CheckDeviceMultiSampleType(CPU *c) {
    uint32_t pq = DW8_ARG(c, 6);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 7, dw8_dxvk_d3d9_check_device_multisample_type(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                                          DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5), pq));
        return;
    }
#endif
    if (pq) wr32(pq, 1u);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}

static void d3d9_CheckDepthStencilMatch(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 6, dw8_dxvk_d3d9_check_depth_stencil_match(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                                      DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}

static void d3d9_CheckDeviceFormatConversion(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_d3d9_check_device_format_conversion(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                                           DW8_ARG(c, 3), DW8_ARG(c, 4)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void d3d9_GetDeviceCaps(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_d3d9_get_device_caps(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3)));
        return;
    }
#endif
    fill_d3dcaps9(DW8_ARG(c, 3));
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void d3d9_GetAdapterMonitor(CPU *c) {
    DW8_RET_STDCALL(c, 2, 0x00010001u);
}

static void d3d9_CreateDevice(CPU *c) {
    uint32_t self     = DW8_ARG(c, 0);
    uint32_t adapter  = DW8_ARG(c, 1);
    uint32_t dev_type = DW8_ARG(c, 2);
    uint32_t hwnd     = DW8_ARG(c, 3);
    uint32_t flags    = DW8_ARG(c, 4);
    uint32_t pp       = DW8_ARG(c, 5);
    uint32_t out      = DW8_ARG(c, 6);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        uint32_t dev_va = 0;
        uint32_t hr = dw8_dxvk_d3d9_create_device(self, adapter, dev_type, hwnd, flags, pp, &dev_va);
        if (hr == DW8_S_OK && pp) {
            uint32_t cw = rd32(pp + 0x00u), ch = rd32(pp + 0x04u);
            if (cw > 0u && ch > 0u) {
                g_d3d9_active_bb_w = cw;
                g_d3d9_active_bb_h = ch;
            }
        }
#if defined(DW8_ENABLE_KTGL_HOOK)
        dw8_ktgl_reset_constants();
        d3d9_ktgl_shared_begin_frame(dev_va);
#endif
        if (hr == DW8_S_OK && dw8_dshow_register_frame_upload_cb) {
            dw8_dshow_register_frame_upload_cb(d3d9_dxvk_upload_bgra_frame);
        }
        d3d9_sc_set_sb_recording(0);
        d3d9_sc_invalidate_all(dev_va);
        d3d9_reset_shader_const_cache();
        d3d9_reset_stub_gamma_ramp();
        if (out) wr32(out, dev_va);
        DW8_RET_STDCALL(c, 7, hr);
        return;
    }
#endif
    (void)self; (void)adapter; (void)dev_type; (void)flags;
    uint32_t def_w = 0u, def_h = 0u;
    d3d9_get_active_bb_dims(0u, &def_w, &def_h);
    uint32_t w = pp ? rd32(pp + 0x00u) : def_w;
    uint32_t h = pp ? rd32(pp + 0x04u) : def_h;
    if (!w) w = def_w;
    if (!h) h = def_h;
    uint32_t fmt = pp ? rd32(pp + 0x08u) : 21u;
    if (!fmt) fmt = 21u;
    uint32_t enable_ds = pp ? rd32(pp + 0x24u) : 1u;
    uint32_t dsfmt = (pp && enable_ds) ? rd32(pp + 0x28u) : 75u;
    if (!dsfmt) dsfmt = 75u;
    const char *fw = getenv("DW8_FORCE_WINDOWED");
    int win = (fw && fw[0] == '1') ? 1 : (pp ? (int)rd32(pp + 0x20u) : 1);
    if (pp) {
        wr32(pp + 0x00u, w);
        wr32(pp + 0x04u, h);
        wr32(pp + 0x08u, fmt);
        if (rd32(pp + 0x0Cu) == 0u) wr32(pp + 0x0Cu, 1u);
        wr32(pp + 0x20u, (uint32_t)win);
        if (win) wr32(pp + 0x30u, 0u);
    }
    g_d3d9_active_bb_w = w;
    g_d3d9_active_bb_h = h;
    uint32_t dev = alloc_d3d_res(get_device_vtbl(), 0, w, h, fmt);
#if !defined(DW8_ENABLE_DXVK_NATIVE)
    memset(&g_vk_sb_rec, 0, sizeof(g_vk_sb_rec));
    vk_sb_seed_defaults(&g_vk_live, w, h);
    vk_reset_surface_singletons(w, h, fmt, dsfmt);
#endif
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    g_active_dev_va         = dev;
    g_active_focus_hwnd     = hwnd;
    g_active_behavior_flags = flags;
    dw8_ktgl_reset_constants();
    if (dw8_vk_active_fast()) {
        uint32_t dummy_h = 0;
        dw8_vk_d3d9_create_device(adapter, dev_type, hwnd, flags, w, h, fmt, dsfmt, win, &dummy_h);
        if (dw8_dshow_register_frame_upload_cb) {
            dw8_dshow_register_frame_upload_cb(d3d9_vk_adreno_upload_bgra_frame);
        }
    }
#endif
    d3d9_sc_set_sb_recording(0);
    d3d9_sc_invalidate_all(dev);
    d3d9_reset_shader_const_cache();
    memset(g_stub_clip_planes, 0, sizeof(g_stub_clip_planes));
    d3d9_reset_stub_gamma_ramp();
    if (out) wr32(out, dev);
    fprintf(stderr, "[d3d9] IDirect3D9::CreateDevice(hwnd=0x%08X, %ux%u) -> IDirect3DDevice9 0x%08X\n",
            hwnd, w, h, dev);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}

static uint32_t get_d3d9_vtbl(void) {
    if (g_vtbl_d3d9) return g_vtbl_d3d9;
    static const char *const names[17] = {
        "QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice",
        "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount",
        "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType",
        "CheckDeviceFormat", "CheckDeviceMultiSampleType",
        "CheckDepthStencilMatch", "CheckDeviceFormatConversion",
        "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"
    };
    static const dw8_shim_fn fns[17] = {
        d3d_unknown_qi,                   /* 0  QueryInterface(3) */
        d3d_unknown_addref,               /* 1  AddRef(1) */
        d3d_unknown_release,              /* 2  Release(1) */
        d3d9_reg_sw_dev,                  /* 3  RegisterSoftwareDevice(2) */
        d3d9_GetAdapterCount,             /* 4  GetAdapterCount(1) */
        d3d9_GetAdapterIdentifier,        /* 5  GetAdapterIdentifier(4) */
        d3d9_GetAdapterModeCount,         /* 6  GetAdapterModeCount(3) */
        d3d9_EnumAdapterModes,            /* 7  EnumAdapterModes(5) */
        d3d9_GetAdapterDisplayMode,       /* 8  GetAdapterDisplayMode(3) */
        d3d9_CheckDeviceType,             /* 9  CheckDeviceType(6) */
        d3d9_CheckDeviceFormat,           /* 10 CheckDeviceFormat(7) */
        d3d9_CheckDeviceMultiSampleType,  /* 11 CheckDeviceMultiSampleType(7) */
        d3d9_CheckDepthStencilMatch,      /* 12 CheckDepthStencilMatch(6) */
        d3d9_CheckDeviceFormatConversion, /* 13 CheckDeviceFormatConversion(5) */
        d3d9_GetDeviceCaps,               /* 14 GetDeviceCaps(4) */
        d3d9_GetAdapterMonitor,           /* 15 GetAdapterMonitor(2) */
        d3d9_CreateDevice,                /* 16 CreateDevice(7) */
    };
    g_vtbl_d3d9 = dw8_com_build_vtable("IDirect3D9", names, fns, 17);
    return g_vtbl_d3d9;
}

/* ============================================================================
 * Exported DLL shims: d3d9.dll (1) + d3dx9_43.dll (7)
 * ============================================================================ */
static void shim_Direct3DCreate9(CPU *c) {
    uint32_t sdk_ver = DW8_ARG(c, 0);
    uint32_t obj = alloc_d3d_res(get_d3d9_vtbl(), 0, 1280, 720, 22);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (!dw8_dxvk_direct3d_create9(sdk_ver, obj)) {
        fprintf(stderr, "[d3d9] WARNING: dxvk-native Direct3DCreate9 failed; returning NULL\n");
        dw8_d3d9_recycle_guest_obj(obj);
        DW8_RET_STDCALL(c, 1, 0u);
        return;
    }
#if defined(DW8_ENABLE_KTGL_HOOK)
    dw8_ktgl_hook_init();
    d3d9_ktgl_shared_begin_frame(0u);
#endif
    __atomic_store_n(&g_dxvk_active, 1, __ATOMIC_RELEASE);
#elif defined(DW8_ENABLE_VK_ADRENO)
    g_active_d3d9_va = obj;
    if (dw8_vk_direct3d_create9(sdk_ver, obj)) {
        __atomic_store_n(&g_vk_adreno_active, 1, __ATOMIC_RELEASE);
        fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> vk_adreno ACTIVE (3040x1904)\n", sdk_ver);
    } else {
        __atomic_store_n(&g_vk_adreno_active, 0, __ATOMIC_RELEASE);
        fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> IDirect3D9 0x%08X (headless stub)\n", sdk_ver, obj);
    }
#else
    fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> IDirect3D9 0x%08X (stub)\n", sdk_ver, obj);
#endif
    DW8_RET_STDCALL(c, 1, obj);
}

static void shim_D3DXMatrixMultiply(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), m1 = DW8_ARG(c, 1), m2 = DW8_ARG(c, 2);
    dw8_d3dx9_matrix_multiply(DW8_PTR(out), DW8_PTR(m1), DW8_PTR(m2));
    DW8_RET_STDCALL(c, 3, out);
}

static void shim_D3DXMatrixInverse(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), pdet = DW8_ARG(c, 1), m = DW8_ARG(c, 2);
    float det = 0.0f;
    void *r = dw8_d3dx9_matrix_inverse(DW8_PTR(out), pdet ? &det : NULL, DW8_PTR(m));
    if (pdet) wrf32(pdet, (double)det);
    DW8_RET_STDCALL(c, 3, r ? out : 0u);
}

static void shim_D3DXMatrixRotationAxis(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), axis = DW8_ARG(c, 1), angle_bits = DW8_ARG(c, 2);
    float angle = 0.0f;
    memcpy(&angle, &angle_bits, 4);
    dw8_d3dx9_matrix_rotation_axis(DW8_PTR(out), DW8_PTR(axis), angle);
    DW8_RET_STDCALL(c, 3, out);
}

static void shim_D3DXMatrixLookAtRH(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), eye = DW8_ARG(c, 1), at = DW8_ARG(c, 2), up = DW8_ARG(c, 3);
    dw8_d3dx9_matrix_look_at_rh(DW8_PTR(out), DW8_PTR(eye), DW8_PTR(at), DW8_PTR(up));
    DW8_RET_STDCALL(c, 4, out);
}

static void shim_D3DXQuaternionRotationMatrix(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), m = DW8_ARG(c, 1);
    dw8_d3dx9_quaternion_rotation_matrix(DW8_PTR(out), DW8_PTR(m));
    DW8_RET_STDCALL(c, 2, out);
}

static void shim_D3DXPlaneFromPoints(CPU *c) {
    uint32_t out = DW8_ARG(c, 0), v1 = DW8_ARG(c, 1), v2 = DW8_ARG(c, 2), v3 = DW8_ARG(c, 3);
    dw8_d3dx9_plane_from_points(DW8_PTR(out), DW8_PTR(v1), DW8_PTR(v2), DW8_PTR(v3));
    DW8_RET_STDCALL(c, 4, out);
}

static void shim_D3DXGetShaderConstantTable(CPU *c) {
    uint32_t pfunc = DW8_ARG(c, 0);
    uint32_t ppct  = DW8_ARG(c, 1);
    uint32_t hr = DW8_S_OK;
    uint32_t ct = dw8_d3d9_ctab_create(pfunc, &hr);
    if (ppct) wr32(ppct, ct);
    DW8_RET_STDCALL(c, 2, hr);
}

void dw8_register_d3d9_shims(void) {
    dw8_register_import("d3d9.dll", "Direct3DCreate9", shim_Direct3DCreate9);

    dw8_register_import("d3dx9_43.dll", "D3DXMatrixMultiply",           shim_D3DXMatrixMultiply);
    dw8_register_import("d3dx9_43.dll", "D3DXMatrixInverse",            shim_D3DXMatrixInverse);
    dw8_register_import("d3dx9_43.dll", "D3DXMatrixRotationAxis",       shim_D3DXMatrixRotationAxis);
    dw8_register_import("d3dx9_43.dll", "D3DXMatrixLookAtRH",           shim_D3DXMatrixLookAtRH);
    dw8_register_import("d3dx9_43.dll", "D3DXQuaternionRotationMatrix", shim_D3DXQuaternionRotationMatrix);
    dw8_register_import("d3dx9_43.dll", "D3DXPlaneFromPoints",          shim_D3DXPlaneFromPoints);
    dw8_register_import("d3dx9_43.dll", "D3DXGetShaderConstantTable",   shim_D3DXGetShaderConstantTable);
}

void dw8_d3d9_shutdown(void) {
    rp6_glyph_release_cache();
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dshow_register_frame_upload_cb) {
        dw8_dshow_register_frame_upload_cb(NULL);
    }
    __atomic_store_n(&g_dxvk_active, 0, __ATOMIC_RELEASE);
    dw8_dxvk_shutdown();
#if defined(DW8_ENABLE_KTGL_HOOK)
    dw8_ktgl_hook_shutdown();
#endif
#elif defined(DW8_ENABLE_VK_ADRENO)
    if (dw8_dshow_register_frame_upload_cb) {
        dw8_dshow_register_frame_upload_cb(NULL);
    }
    __atomic_store_n(&g_vk_adreno_active, 0, __ATOMIC_RELEASE);
    dw8_vk_shutdown();
    pthread_mutex_lock(&g_vk_fmv_mtx);
    free(g_vk_fmv_scratch);
    g_vk_fmv_scratch     = NULL;
    g_vk_fmv_scratch_cap = 0u;
    pthread_mutex_unlock(&g_vk_fmv_mtx);
#endif
    dw8_d3d9_ctab_shutdown();
    d3d9_glyph_tag_clear_all();
    d3d9_subres_parent_clear_all();

    g_vtbl_surface    = 0;
    g_vtbl_texture    = 0;
    g_vtbl_cubetex    = 0;
    g_vtbl_voltex     = 0;
    g_vtbl_volume     = 0;
    g_vtbl_buffer     = 0;
    g_vtbl_ibuffer    = 0;
    g_vtbl_ibuffer32  = 0;
    g_vtbl_shader     = 0;
    g_vtbl_stateblock = 0;
    g_vtbl_query      = 0;
    g_vtbl_d3d9       = 0;
    g_vtbl_device     = 0;
    g_d3d9_active_bb_w = 0u;
    g_d3d9_active_bb_h = 0u;

#if !defined(DW8_ENABLE_DXVK_NATIVE)
    vk_sb_shutdown_all();
#endif
#if !defined(DW8_ENABLE_DXVK_NATIVE) && defined(DW8_ENABLE_VK_ADRENO)
    g_active_d3d9_va        = 0u;
    g_active_dev_va         = 0u;
    g_active_focus_hwnd     = 0u;
    g_active_behavior_flags = 0u;
#endif

    pthread_mutex_lock(&g_vk_surf_mtx);
    g_vk_backbuf_surf_va = 0u;
    g_vk_def_ds_surf_va  = 0u;
    memset(g_vk_cur_rt_surf, 0, sizeof(g_vk_cur_rt_surf));
    g_vk_cur_ds_surf     = 0u;
    memset(g_vk_surf0, 0, sizeof(g_vk_surf0));
    pthread_mutex_unlock(&g_vk_surf_mtx);

    pthread_mutex_lock(&g_com_fl_mtx);
    memset(g_com_freelist, 0, sizeof(g_com_freelist));
    g_com_freelist_cnt = 0;
    pthread_mutex_unlock(&g_com_fl_mtx);

    pthread_mutex_lock(&g_sc_mtx);
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.epoch = 1ull;
    g_stat_state_calls = 0;
    g_stat_state_hits  = 0;
    pthread_mutex_unlock(&g_sc_mtx);

    d3d9_reset_shader_const_cache();
    memset(g_stub_clip_planes, 0, sizeof(g_stub_clip_planes));
    d3d9_reset_stub_gamma_ramp();

    dw8_frame_csv_close();
    g_frame_csv_inited = 0;
    g_prev_wall_ns     = 0;
    g_prev_cpu_ns      = 0;

    g_d3d9_max_frames  = 0;
    g_d3d9_frames      = 0;
    g_stat_tex         = 0;
    g_stat_vb          = 0;
    g_stat_ib          = 0;
    g_stat_rt          = 0;
    g_stat_vs          = 0;
    g_stat_ps          = 0;
    g_stat_vdecl       = 0;
    g_stat_draws       = 0;
    __atomic_store_n(&g_draws_this_frame, 0u, __ATOMIC_RELAXED);
    g_last_frame_draws = 0;
    g_peak_frame_draws = 0;
    g_peak_frame_num   = 0;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    memset(g_d3d9_det_shaders, 0, sizeof(g_d3d9_det_shaders));
#endif
}
