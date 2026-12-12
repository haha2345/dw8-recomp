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
#include "dxvk_backend.h"
#include "rp6_glyphs.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef DW8_ENABLE_DXVK_NATIVE
/* TU-local write-once mirror of dw8_dxvk_is_active() to avoid a cross-TU call + acquire fence per draw/state call */
static int g_dxvk_active = 0;
static inline int dw8_dxvk_active_fast(void) {
    return __builtin_expect(__atomic_load_n(&g_dxvk_active, __ATOMIC_RELAXED), 1);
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

void dw8_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
    if (!d3d9_sc_is_sb_recording()) {
        float (*dst)[4] = is_ps ? g_ps_const_f : g_vs_const_f;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_set_shader_const_f(is_ps, start_reg, data, vec4_count);
#endif
}

void dw8_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
    if (!d3d9_sc_is_sb_recording()) {
        int32_t (*dst)[4] = is_ps ? g_ps_const_i : g_vs_const_i;
        memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_set_shader_const_i(is_ps, start_reg, data, vec4_count);
#endif
}

void dw8_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    if (!data || count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
    if (!d3d9_sc_is_sb_recording()) {
        uint32_t *dst = is_ps ? g_ps_const_b : g_vs_const_b;
        memcpy(&dst[start_reg], data, (size_t)count * 4u);
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_set_shader_const_b(is_ps, start_reg, data, count);
#endif
}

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

static inline int d3d9_sc_ready_locked(uint32_t dev_va) {
    if (__builtin_expect(g_sc.in_sb_recording != 0, 0)) return 0;
    if (__builtin_expect(g_sc.dev_va != dev_va, 0)) {
        d3d9_sc_invalidate_all_locked(dev_va);
    }
    return 1;
}

static inline int d3d9_sc_map_sampler(uint32_t stage) {
    if (__builtin_expect(stage < 16u, 1)) return (int)stage;
    if (stage >= 256u && stage <= 260u) return (int)(16u + (stage - 256u));
    return -1;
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
    if (g_sc.ps_valid && g_sc.ps_va == guest_va) g_sc.ps_valid = 0;
    if (g_sc.vdecl_valid && g_sc.vdecl_va == guest_va) g_sc.vdecl_valid = 0;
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

void dw8_d3d9_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_set_dump_frame(frame_num, ppm_path);
#else
    (void)frame_num;
    (void)ppm_path;
#endif
}

void dw8_d3d9_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    dw8_dxvk_add_dump_frame(frame_num, ppm_path);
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
#define DEF_OK_N(N) static void d3d_ok_##N(CPU *c) { DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_OK_N(1) DEF_OK_N(2) DEF_OK_N(3) DEF_OK_N(4) DEF_OK_N(5) DEF_OK_N(7)
#undef DEF_OK_N

static void d3d_unknown_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t ppv  = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) dw8_dxvk_addref(self);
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
    (void)self;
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
static uint32_t g_vtbl_surface    = 0;
static uint32_t g_vtbl_texture    = 0;
static uint32_t g_vtbl_cubetex    = 0;
static uint32_t g_vtbl_voltex     = 0;
static uint32_t g_vtbl_volume     = 0;
static uint32_t g_vtbl_buffer     = 0;
static uint32_t g_vtbl_shader     = 0;
static uint32_t g_vtbl_stateblock = 0;
static uint32_t g_vtbl_query      = 0;
static uint32_t g_vtbl_d3d9       = 0;
static uint32_t g_vtbl_device     = 0;

static uint32_t get_surface_vtbl(void);
static uint32_t get_texture_vtbl(void);
static uint32_t get_cubetex_vtbl(void);
static uint32_t get_voltex_vtbl(void);
static uint32_t get_volume_vtbl(void);
static uint32_t get_buffer_vtbl(void);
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
    wr32(obj + 0x1Cu, 0xFFFFFFFFu); /* glyph_spr = -1 (untagged) */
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
        case DW8_D3D9_KIND_IBUFFER:     vtbl = get_buffer_vtbl();     break;
        case DW8_D3D9_KIND_STATEBLOCK:  vtbl = get_stateblock_vtbl(); break;
        case DW8_D3D9_KIND_QUERY:       vtbl = get_query_vtbl();      break;
        case DW8_D3D9_KIND_VDECL:
        case DW8_D3D9_KIND_VSHADER:
        case DW8_D3D9_KIND_PSHADER:
        default:                        vtbl = get_shader_vtbl();     break;
    }
    return alloc_d3d_res(vtbl, 0, w, h, fmt);
}

void dw8_d3d9_recycle_guest_obj(uint32_t guest_va) {
    if (!guest_va) return;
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
#define DW8_RP6_TEX_CACHE_CAP 128u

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
        layout < 0 || layout >= DW8_GLYPH_LAYOUT_ORIG) {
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
    (void)rect; (void)flags;
    uint32_t w   = rd32(self + 0x0C);
    uint32_t buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t h = rd32(self + 0x10);
        uint32_t sz = (w ? w : 256u) * (h ? h : 256u) * 4u;
        if (sz > 16u * 1024u * 1024u) sz = 16u * 1024u * 1024u;
        buf = dw8_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) {
        wr32(lr + 0, (w ? w : 256u) * 4u); /* Pitch */
        wr32(lr + 4, buf);                 /* pBits */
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
#endif
    (void)self;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static uint32_t get_surface_vtbl(void) {
    if (g_vtbl_surface) return g_vtbl_surface;
    static const dw8_shim_fn fns[17] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        d3d_ok_3,            /* 11 GetContainer(3) */
        surf_GetDesc,        /* 12 GetDesc(2) */
        surf_LockRect,       /* 13 LockRect(4) */
        surf_UnlockRect,     /* 14 UnlockRect(1) */
        d3d_ok_2,            /* 15 GetDC(2) */
        d3d_ok_2,            /* 16 ReleaseDC(2) */
    };
    g_vtbl_surface = dw8_com_build_vtable("IDirect3DSurface9", NULL, fns, 17);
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
    (void)self;
    DW8_RET_STDCALL(c, 1, 1u);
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
    (void)level;
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  3u); /* D3DRTYPE_TEXTURE */
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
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
        uint32_t s = alloc_d3d_res(get_surface_vtbl(), 0,
                                   rd32(self + 0x0C), rd32(self + 0x10), rd32(self + 0x14));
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
    (void)level; (void)rect; (void)flags;
    uint32_t w   = rd32(self + 0x0C);
    uint32_t buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t h = rd32(self + 0x10);
        uint32_t sz = (w ? w : 64u) * (h ? h : 64u) * 4u;
        if (sz > 16u * 1024u * 1024u) sz = 16u * 1024u * 1024u;
        buf = dw8_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) {
        wr32(lr + 0, (w ? w : 64u) * 4u);
        wr32(lr + 4, buf);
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
    if (level == 0u && is_valid_guest_com_va_c(self)) {
        uint32_t fmt = rd32(self + 0x14u);
        uint32_t w   = rd32(self + 0x0Cu);
        uint32_t h   = rd32(self + 0x10u);
        uint32_t buf = rd32(self + 0x04u);
        if (fmt == 21u && buf != 0u && w > 0u && w <= 128u && h > 0u && h <= 64u) {
            int spr = dw8_rp6_identify_pack7_tex(w, h, w * 4u, DW8_PTR(buf));
            __atomic_store_n((uint32_t *)DW8_PTR(self + 0x1Cu),
                             (uint32_t)(int32_t)spr, __ATOMIC_RELEASE);
        }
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
        d3d_ok_5,                /* 4  SetPrivateData(5) */
        d3d_ok_4,                /* 5  GetPrivateData(4) */
        d3d_ok_2,                /* 6  FreePrivateData(2) */
        d3d_ok_2,                /* 7  SetPriority(2) */
        d3d_ok_1,                /* 8  GetPriority(1) */
        d3d_ok_1,                /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_ok_2,                /* 14 SetAutoGenFilterType(2) */
        d3d_ok_1,                /* 15 GetAutoGenFilterType(1) */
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
    (void)level;
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  5u); /* D3DRTYPE_CUBETEXTURE */
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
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
    (void)face; (void)level;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, rd32(self + 0x0C), rd32(self + 0x10), rd32(self + 0x14)));
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void cube_LockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), level = DW8_ARG(c, 2);
    uint32_t lr = DW8_ARG(c, 3), rect = DW8_ARG(c, 4), flags = DW8_ARG(c, 5);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 6, dw8_dxvk_cube_lock_rect(self, face, level, lr, rect, flags)); return; }
#endif
    (void)face; (void)level; (void)rect; (void)flags;
    uint32_t w = rd32(self + 0x0C), buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t sz = (w ? w : 64u) * (w ? w : 64u) * 4u;
        buf = dw8_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) { wr32(lr + 0, (w ? w : 64u) * 4u); wr32(lr + 4, buf); }
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}
static void cube_UnlockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), face = DW8_ARG(c, 1), level = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_cube_unlock_rect(self, face, level)); return; }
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
        d3d_ok_5,                /* 4  SetPrivateData(5) */
        d3d_ok_4,                /* 5  GetPrivateData(4) */
        d3d_ok_2,                /* 6  FreePrivateData(2) */
        d3d_ok_2,                /* 7  SetPriority(2) */
        d3d_ok_1,                /* 8  GetPriority(1) */
        d3d_ok_1,                /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_ok_2,                /* 14 SetAutoGenFilterType(2) */
        d3d_ok_1,                /* 15 GetAutoGenFilterType(1) */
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
    (void)self; (void)iid;
    if (out) wr32(out, 0u);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void stub_write_vol_desc(uint32_t self, uint32_t desc) {
    if (!desc) return;
    memset(DW8_PTR(desc), 0, 28u);
    wr32(desc + 0u,  rd32(self + 0x14u));
    wr32(desc + 4u,  4u); /* D3DRTYPE_VOLUME */
    wr32(desc + 16u, rd32(self + 0x0Cu));
    wr32(desc + 20u, rd32(self + 0x10u));
    wr32(desc + 24u, 1u);
}

static void stub_lock_box_fallback(uint32_t self, uint32_t lb) {
    uint32_t w = rd32(self + 0x0Cu);
    uint32_t h = rd32(self + 0x10u);
    uint32_t row_pitch = (w ? w : 16u) * 4u;
    uint32_t slice_pitch = row_pitch * (h ? h : 16u);
    uint32_t buf = rd32(self + 0x04u);
    if (!buf) {
        uint32_t sz = slice_pitch;
        if (sz > 16u * 1024u * 1024u) sz = 16u * 1024u * 1024u;
        buf = dw8_heap_alloc(sz, 1);
        wr32(self + 0x04u, buf);
        wr32(self + 0x08u, sz);
    }
    if (lb) {
        wr32(lb + 0u, row_pitch);
        wr32(lb + 4u, slice_pitch);
        wr32(lb + 8u, buf);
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
    stub_write_vol_desc(self, desc);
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
    (void)box; (void)flags;
    stub_lock_box_fallback(self, lb);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void vol_UnlockBox(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_vol_unlock_box(self));
        return;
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
        d3d_ok_5,                /* 4  SetPrivateData(5) */
        d3d_ok_4,                /* 5  GetPrivateData(4) */
        d3d_ok_2,                /* 6  FreePrivateData(2) */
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
    (void)level;
    stub_write_vol_desc(self, desc);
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
    (void)level;
    if (out) {
        uint32_t v = alloc_d3d_res(get_volume_vtbl(), 0,
                                   rd32(self + 0x0Cu), rd32(self + 0x10u), rd32(self + 0x14u));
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
    (void)level; (void)box; (void)flags;
    stub_lock_box_fallback(self, lb);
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
        d3d_ok_5,                /* 4  SetPrivateData(5) */
        d3d_ok_4,                /* 5  GetPrivateData(4) */
        d3d_ok_2,                /* 6  FreePrivateData(2) */
        d3d_ok_2,                /* 7  SetPriority(2) */
        d3d_ok_1,                /* 8  GetPriority(1) */
        d3d_ok_1,                /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_ok_2,                /* 14 SetAutoGenFilterType(2) */
        d3d_ok_1,                /* 15 GetAutoGenFilterType(1) */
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
    if (ppdata) wr32(ppdata, buf + (offset < bsz ? offset : 0u));
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void buf_Unlock(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 1, dw8_dxvk_buf_unlock(self));
        return;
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
    (void)self; (void)desc;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static uint32_t get_buffer_vtbl(void) {
    if (g_vtbl_buffer) return g_vtbl_buffer;
    static const dw8_shim_fn fns[14] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        buf_Lock,            /* 11 Lock(5) */
        buf_Unlock,          /* 12 Unlock(1) */
        buf_GetDesc,         /* 13 GetDesc(2) */
    };
    g_vtbl_buffer = dw8_com_build_vtable("IDirect3DBuffer9", NULL, fns, 14);
    return g_vtbl_buffer;
}

/* ============================================================================
 * IDirect3DStateBlock9 (6 slots), IDirect3DQuery9 (8 slots), Shaders/VDecl (8)
 * ============================================================================ */
static void sb_Capture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_sb_capture(self)); return; }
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
        d3d_res_GetDevice, d3d_ok_1, d3d_ok_1, query_Issue, query_GetData
    };
    g_vtbl_query = dw8_com_build_vtable("IDirect3DQuery9", NULL, fns, 8);
    return g_vtbl_query;
}

static uint32_t get_shader_vtbl(void) {
    if (g_vtbl_shader) return g_vtbl_shader;
    static const dw8_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, d3d_ok_3, d3d_ok_2, d3d_ok_2, d3d_ok_1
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
#endif
    (void)self; (void)out;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetDisplayMode(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), sc = DW8_ARG(c, 1), pmode = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_display_mode(self, sc, pmode)); return; }
#endif
    (void)self; (void)sc;
    if (pmode) { wr32(pmode + 0, 1280u); wr32(pmode + 4, 720u); wr32(pmode + 8, 60u); wr32(pmode + 12, 22u); }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetCreationParameters(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), params = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_creation_parameters(self, params)); return; }
#endif
    (void)self; (void)params;
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_Reset(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), pp = DW8_ARG(c, 1);
    rp6_glyph_release_cache();
    d3d9_sc_invalidate_all(self);
    d3d9_reset_shader_const_cache();
    d3d9_reset_stub_gamma_ramp();
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_reset(self, pp)); return; }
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
    (void)self; (void)levels; (void)usage; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_texture_vtbl(), 0, w, h, fmt));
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
    (void)self; (void)depth; (void)levels; (void)usage; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_voltex_vtbl(), 0, w, h, fmt));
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
    (void)self; (void)levels; (void)usage; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_cubetex_vtbl(), 0, edge ? edge : 64u, edge ? edge : 64u, fmt ? fmt : 21u));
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
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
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
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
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
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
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
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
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
        uint32_t spr = __atomic_load_n((const uint32_t *)DW8_PTR(src + 0x1Cu), __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)DW8_PTR(dst + 0x1Cu), spr, __ATOMIC_RELEASE);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetRenderTargetData(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_render_target_data(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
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
#endif
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
}
static void dev_ColorFill(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_color_fill(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3)));
        return;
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
    (void)self; (void)sc; (void)bb; (void)type;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 22));
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_SetRenderTarget(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_set_render_target(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
    }
#endif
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
    (void)self; (void)idx;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 22));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetDepthStencilSurface(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_set_depth_stencil_surface(DW8_ARG(c, 0), DW8_ARG(c, 1)));
        return;
    }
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
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 75));
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_BeginScene(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_begin_scene(DW8_ARG(c, 0))); return; }
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}
static void dev_EndScene(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 1, dw8_dxvk_dev_end_scene(DW8_ARG(c, 0))); return; }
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
#endif
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_SetTransform(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_set_transform(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2))); return; }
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
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetViewport(CPU *c) {
    uint32_t vp = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_viewport(DW8_ARG(c, 0), vp)); return; }
#endif
    if (vp) {
        wr32(vp + 0, 0); wr32(vp + 4, 0); wr32(vp + 8, 1280); wr32(vp + 12, 720);
        wrf32(vp + 16, 0.0); wrf32(vp + 20, 1.0);
    }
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
#endif
    if (out && state < 256u) {
        pthread_mutex_lock(&g_sc_mtx);
        if (g_sc.dev_va == self && (g_sc.rs_valid[state >> 6] & (1ull << (state & 63u)))) {
            wr32(out, g_sc.rs_val[state]);
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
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
    (void)self; (void)type;
    if (out) wr32(out, alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0));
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
    if (out) wr32(out, alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0));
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
#endif
    if (out) {
        int slot = d3d9_sc_map_sampler(stage);
        uint32_t val = 0u;
        if (slot >= 0) {
            pthread_mutex_lock(&g_sc_mtx);
            if (g_sc.dev_va == self && (g_sc.tex_valid & (1u << (uint32_t)slot))) {
                val = g_sc.tex_va[slot];
            }
            pthread_mutex_unlock(&g_sc_mtx);
        }
        wr32(out, val);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), tex = DW8_ARG(c, 2);
    if (is_valid_guest_com_va_c(tex)) {
        int32_t spr = (int32_t)__atomic_load_n((const uint32_t *)DW8_PTR(tex + 0x1Cu), __ATOMIC_ACQUIRE);
        if (__builtin_expect(spr >= 114 && spr <= 160, 0)) {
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
#endif
    if (out && stage < 8u && type < 36u) {
        pthread_mutex_lock(&g_sc_mtx);
        if (g_sc.dev_va == self && (g_sc.tss_valid[stage] & (1ull << type))) {
            wr32(out, g_sc.tss_val[stage][type]);
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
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
#endif
    int slot = d3d9_sc_map_sampler(samp);
    if (out && slot >= 0 && type < 16u) {
        pthread_mutex_lock(&g_sc_mtx);
        if (g_sc.dev_va == self && (g_sc.ss_valid[slot] & (uint16_t)(1u << type))) {
            wr32(out, g_sc.ss_val[slot][type]);
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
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
#endif
    (void)self;
    if (plane && idx < 8u) {
        memcpy(g_stub_clip_planes[idx], DW8_PTR(plane), 16u);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetClipPlane(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), idx = DW8_ARG(c, 1), plane = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_dev_get_clip_plane(self, idx, plane));
        return;
    }
#endif
    (void)self;
    if (plane) {
        if (idx < 8u) memcpy(DW8_PTR(plane), g_stub_clip_planes[idx], 16u);
        else memset(DW8_PTR(plane), 0, 16u);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetScissorRect(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_set_scissor_rect(DW8_ARG(c, 0), DW8_ARG(c, 1))); return; }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_GetScissorRect(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) { DW8_RET_STDCALL(c, 2, dw8_dxvk_dev_get_scissor_rect(DW8_ARG(c, 0), DW8_ARG(c, 1))); return; }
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
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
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
#endif
    if (out) {
        pthread_mutex_lock(&g_sc_mtx);
        uint32_t va = (g_sc.dev_va == self && g_sc.vdecl_valid) ? g_sc.vdecl_va : 0u;
        pthread_mutex_unlock(&g_sc_mtx);
        wr32(out, va);
    }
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
#endif
    if (out) {
        pthread_mutex_lock(&g_sc_mtx);
        if (g_sc.dev_va == self && g_sc.fvf_valid) wr32(out, g_sc.fvf_val);
        pthread_mutex_unlock(&g_sc_mtx);
    }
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
        if (out) wr32(out, vs_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetVertexShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), vs = DW8_ARG(c, 1);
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
#endif
    (void)self;
    if (out) wr32(out, 0);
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
        if (out) wr32(out, ps_va);
        DW8_RET_STDCALL(c, 3, hr);
        return;
    }
#endif
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_SetPixelShader(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ps = DW8_ARG(c, 1);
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
#endif
    (void)self;
    if (out) wr32(out, 0);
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
#endif
    uint32_t vb = 0u, off = 0u, str = 0u;
    if (st < 16u) {
        pthread_mutex_lock(&g_sc_mtx);
        if (g_sc.dev_va == self && (g_sc.stream_valid & (uint16_t)(1u << st))) {
            vb  = g_sc.stream_vb[st];
            off = g_sc.stream_off[st];
            str = g_sc.stream_stride[st];
        }
        pthread_mutex_unlock(&g_sc_mtx);
    }
    if (out_vb)  wr32(out_vb,  vb);
    if (out_off) wr32(out_off, off);
    if (out_str) wr32(out_str, str);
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
#endif
    if (out) {
        pthread_mutex_lock(&g_sc_mtx);
        uint32_t va = (g_sc.dev_va == self && g_sc.ib_valid) ? g_sc.ib_va : 0u;
        pthread_mutex_unlock(&g_sc_mtx);
        wr32(out, va);
    }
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
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 4, dw8_dxvk_dev_draw_primitive(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}
static void dev_DrawIndexedPrimitive(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 7, dw8_dxvk_dev_draw_indexed_primitive(DW8_ARG(c, 0), DW8_ARG(c, 1), (int32_t)DW8_ARG(c, 2),
                                                                  DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_DrawPrimitiveUP(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
    /* Per D3D9 spec, DrawPrimitiveUP resets StreamSource[0] to NULL */
    pthread_mutex_lock(&g_sc_mtx);
    g_sc.stream_valid &= (uint16_t)~1u;
    g_sc.epoch++;
    pthread_mutex_unlock(&g_sc_mtx);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 5, dw8_dxvk_dev_draw_primitive_up(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_DrawIndexedPrimitiveUP(CPU *c) {
    __atomic_fetch_add(&g_draws_this_frame, 1u, __ATOMIC_RELAXED);
    /* Per D3D9 spec, DrawIndexedPrimitiveUP resets StreamSource[0] and Indices to NULL */
    pthread_mutex_lock(&g_sc_mtx);
    g_sc.stream_valid &= (uint16_t)~1u;
    g_sc.ib_valid = 0;
    g_sc.epoch++;
    pthread_mutex_unlock(&g_sc_mtx);
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 9, dw8_dxvk_dev_draw_indexed_primitive_up(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2), DW8_ARG(c, 3),
                                                                     DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6), DW8_ARG(c, 7), DW8_ARG(c, 8)));
        return;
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
        fprintf(stderr, "[host] Reached --max-frames %u cleanly; exiting with code 0.\n", g_d3d9_max_frames);
        fflush(stderr);
        exit(0);
    }
    DW8_RET_STDCALL(c, 5, hr);
}

static uint32_t get_device_vtbl(void) {
    if (g_vtbl_device) return g_vtbl_device;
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
        d3d_ok_4,                       /* 10  SetCursorProperties(4) */
        d3d_ok_4,                       /* 11  SetCursorPosition(4) */
        d3d_ok_2,                       /* 12  ShowCursor(2) */
        d3d_ok_3,                       /* 13  CreateAdditionalSwapChain(3) */
        d3d_ok_3,                       /* 14  GetSwapChain(3) */
        d3d_ok_1,                       /* 15  GetNumberOfSwapChains(1) */
        dev_Reset,                      /* 16  Reset(2) */
        dev_Present,                    /* 17  Present(5) */
        dev_GetBackBuffer,              /* 18  GetBackBuffer(5) */
        d3d_ok_3,                       /* 19  GetRasterStatus(3) */
        d3d_ok_2,                       /* 20  SetDialogBoxMode(2) */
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
        d3d_ok_3,                       /* 33  GetFrontBufferData(3) */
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
        d3d_ok_3,                       /* 46  MultiplyTransform(3) */
        dev_SetViewport,                /* 47  SetViewport(2) */
        dev_GetViewport,                /* 48  GetViewport(2) */
        d3d_ok_2,                       /* 49  SetMaterial(2) */
        d3d_ok_2,                       /* 50  GetMaterial(2) */
        d3d_ok_3,                       /* 51  SetLight(3) */
        d3d_ok_3,                       /* 52  GetLight(3) */
        d3d_ok_3,                       /* 53  LightEnable(3) */
        d3d_ok_3,                       /* 54  GetLightEnable(3) */
        dev_SetClipPlane,               /* 55  SetClipPlane(3) */
        dev_GetClipPlane,               /* 56  GetClipPlane(3) */
        dev_SetRenderState,             /* 57  SetRenderState(3) */
        dev_GetRenderState,             /* 58  GetRenderState(3) */
        dev_CreateStateBlock,           /* 59  CreateStateBlock(3) */
        dev_BeginStateBlock,            /* 60  BeginStateBlock(1) */
        dev_EndStateBlock,              /* 61  EndStateBlock(2) */
        d3d_ok_2,                       /* 62  SetClipStatus(2) */
        d3d_ok_2,                       /* 63  GetClipStatus(2) */
        dev_GetTexture,                 /* 64  GetTexture(3) */
        dev_SetTexture,                 /* 65  SetTexture(3) */
        dev_GetTextureStageState,       /* 66  GetTextureStageState(4) */
        dev_SetTextureStageState,       /* 67  SetTextureStageState(4) */
        dev_GetSamplerState,            /* 68  GetSamplerState(4) */
        dev_SetSamplerState,            /* 69  SetSamplerState(4) */
        dev_ValidateDevice,             /* 70  ValidateDevice(2) */
        d3d_ok_3,                       /* 71  SetPaletteEntries(3) */
        d3d_ok_3,                       /* 72  GetPaletteEntries(3) */
        d3d_ok_2,                       /* 73  SetCurrentTexturePalette(2) */
        d3d_ok_2,                       /* 74  GetCurrentTexturePalette(2) */
        dev_SetScissorRect,             /* 75  SetScissorRect(2) */
        dev_GetScissorRect,             /* 76  GetScissorRect(2) */
        d3d_ok_2,                       /* 77  SetSoftwareVertexProcessing(2) */
        d3d_ok_1,                       /* 78  GetSoftwareVertexProcessing(1) */
        d3d_ok_2,                       /* 79  SetNPatchMode(2) */
        d3d_ok_1,                       /* 80  GetNPatchMode(1) */
        dev_DrawPrimitive,              /* 81  DrawPrimitive(4) */
        dev_DrawIndexedPrimitive,       /* 82  DrawIndexedPrimitive(7) */
        dev_DrawPrimitiveUP,            /* 83  DrawPrimitiveUP(5) */
        dev_DrawIndexedPrimitiveUP,     /* 84  DrawIndexedPrimitiveUP(9) */
        d3d_ok_7,                       /* 85  ProcessVertices(7) */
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
        d3d_ok_3,                       /* 103 GetStreamSourceFreq(3) */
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
        d3d_ok_4,                       /* 115 DrawRectPatch(4) */
        d3d_ok_4,                       /* 116 DrawTriPatch(4) */
        d3d_ok_2,                       /* 117 DeletePatch(2) */
        dev_CreateQuery,                /* 118 CreateQuery(3) */
    };
    g_vtbl_device = dw8_com_build_vtable("IDirect3DDevice9", NULL, fns, 119);
    return g_vtbl_device;
}

/* ============================================================================
 * Shared D3DCAPS9 filler (stub fallback)
 * ============================================================================ */
static void fill_d3dcaps9(uint32_t caps_va) {
    if (!caps_va) return;
    memset(DW8_PTR(caps_va), 0, 304);
    wr32(caps_va + 0x00, 1u);          /* DeviceType = D3DDEVTYPE_HAL */
    wr32(caps_va + 0x04, 0u);          /* AdapterOrdinal = 0 */
    wr32(caps_va + 0x08, 0x00020000u); /* Caps */
    wr32(caps_va + 0x0C, 0x20020000u); /* Caps2 */
    wr32(caps_va + 0x10, 0x000003A0u); /* Caps3 */
    wr32(caps_va + 0x14, 0x80000001u); /* PresentationIntervals */
    wr32(caps_va + 0x1C, 0x001BBEF0u); /* DevCaps */
    wr32(caps_va + 0x20, 0x001FCCF2u); /* PrimitiveMiscCaps */
    wr32(caps_va + 0x24, 0x07732191u); /* RasterCaps */
    wr32(caps_va + 0x28, 0x000000FFu); /* ZCmpCaps */
    wr32(caps_va + 0x2C, 0x00003FFFu); /* SrcBlendCaps */
    wr32(caps_va + 0x30, 0x00003FFFu); /* DestBlendCaps */
    wr32(caps_va + 0x34, 0x000000FFu); /* AlphaCmpCaps */
    wr32(caps_va + 0x38, 0x00084208u); /* ShadeCaps */
    wr32(caps_va + 0x3C, 0x0001EC45u); /* TextureCaps */
    wr32(caps_va + 0x40, 0x03030700u); /* TextureFilterCaps */
    wr32(caps_va + 0x44, 0x03030700u); /* CubeTextureFilterCaps */
    wr32(caps_va + 0x48, 0x03030700u); /* VolumeTextureFilterCaps */
    wr32(caps_va + 0x4C, 0x0000003Fu); /* TextureAddressCaps */
    wr32(caps_va + 0x50, 0x0000003Fu); /* VolumeTextureAddressCaps */
    wr32(caps_va + 0x54, 0x0000001Fu); /* LineCaps */
    wr32(caps_va + 0x58, 4096u);       /* MaxTextureWidth */
    wr32(caps_va + 0x5C, 4096u);       /* MaxTextureHeight */
    wr32(caps_va + 0x60, 2048u);       /* MaxVolumeExtent */
    wr32(caps_va + 0x64, 8192u);       /* MaxTextureRepeat */
    wr32(caps_va + 0x68, 4096u);       /* MaxTextureAspectRatio */
    wr32(caps_va + 0x6C, 16u);         /* MaxAnisotropy */
    wr32(caps_va + 0x8C, 0x000001FFu); /* StencilCaps */
    wr32(caps_va + 0x94, 0x03FFFFFFu); /* TextureOpCaps */
    wr32(caps_va + 0x98, 8u);          /* MaxTextureBlendStages */
    wr32(caps_va + 0x9C, 8u);          /* MaxSimultaneousTextures */
    wr32(caps_va + 0xA0, 0x0000017Bu); /* VertexProcessingCaps */
    wr32(caps_va + 0xA4, 8u);          /* MaxActiveLights */
    wr32(caps_va + 0xA8, 6u);          /* MaxUserClipPlanes */
    wr32(caps_va + 0xAC, 4u);          /* MaxVertexBlendMatrices */
    wr32(caps_va + 0xB0, 255u);        /* MaxVertexBlendMatrixIndex */
    wr32(caps_va + 0xB8, 0x00FFFFFFu); /* MaxPrimitiveCount */
    wr32(caps_va + 0xBC, 0x00FFFFFFu); /* MaxVertexIndex */
    wr32(caps_va + 0xC0, 16u);         /* MaxStreams */
    wr32(caps_va + 0xC4, 255u);        /* MaxStreamStride */
    wr32(caps_va + 0xC8, 0xFFFE0300u); /* VertexShaderVersion = vs_3_0 */
    wr32(caps_va + 0xCC, 256u);        /* MaxVertexShaderConst */
    wr32(caps_va + 0xD0, 0xFFFF0300u); /* PixelShaderVersion = ps_3_0 */
    wr32(caps_va + 0xDC, 0x00000051u); /* DevCaps2 */
    wr32(caps_va + 0xEC, 0x000003FFu); /* DeclTypes */
    wr32(caps_va + 0xF0, 4u);          /* NumSimultaneousRTs */
    wr32(caps_va + 0x114, 0x00010000u);/* MaxVShaderInstructionsExecuted */
    wr32(caps_va + 0x118, 0x00010000u);/* MaxPShaderInstructionsExecuted */
    wr32(caps_va + 0x11C, 4096u);      /* MaxVertexShader30InstructionSlots */
    wr32(caps_va + 0x120, 4096u);      /* MaxPixelShader30InstructionSlots */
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

static void d3d9_GetAdapterModeCount(CPU *c) {
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 3, dw8_dxvk_d3d9_get_adapter_mode_count(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2)));
        return;
    }
#endif
    DW8_RET_STDCALL(c, 3, 2u); /* 1280x720 and 1920x1080 */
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
    if (pmode) {
        wr32(pmode + 0,  mode == 0 ? 1280u : 1920u);
        wr32(pmode + 4,  mode == 0 ? 720u  : 1080u);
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
        wr32(pmode + 0,  1280u);
        wr32(pmode + 4,  720u);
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
#ifdef DW8_ENABLE_DXVK_NATIVE
    if (dw8_dxvk_active_fast()) {
        DW8_RET_STDCALL(c, 7, dw8_dxvk_d3d9_check_device_format(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2),
                                                                DW8_ARG(c, 3), DW8_ARG(c, 4), DW8_ARG(c, 5), DW8_ARG(c, 6)));
        return;
    }
#endif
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
    uint32_t w = pp ? rd32(pp + 0) : 1280u;
    uint32_t h = pp ? rd32(pp + 4) : 720u;
    uint32_t dev = alloc_d3d_res(get_device_vtbl(), 0, w, h, 22u);
    d3d9_sc_set_sb_recording(0);
    d3d9_sc_invalidate_all(dev);
    d3d9_reset_shader_const_cache();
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
        d3d_ok_2,                         /* 3  RegisterSoftwareDevice(2) */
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
    __atomic_store_n(&g_dxvk_active, 1, __ATOMIC_RELEASE);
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
    __atomic_store_n(&g_dxvk_active, 0, __ATOMIC_RELEASE);
    dw8_dxvk_shutdown();
#endif
    dw8_d3d9_ctab_shutdown();

    g_vtbl_surface    = 0;
    g_vtbl_texture    = 0;
    g_vtbl_cubetex    = 0;
    g_vtbl_voltex     = 0;
    g_vtbl_volume     = 0;
    g_vtbl_buffer     = 0;
    g_vtbl_shader     = 0;
    g_vtbl_stateblock = 0;
    g_vtbl_query      = 0;
    g_vtbl_d3d9       = 0;
    g_vtbl_device     = 0;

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
}
