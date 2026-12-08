/*
 * runtime/d3d9_bridge/d3d9_shim.c
 *
 * Stage-1 D3D9 (Direct3DCreate9 + synthetic IDirect3D9 / IDirect3DDevice9 /
 * resource COM objects) and d3dx9_43.dll (6 math functions wired to
 * d3dx9_math.cpp + D3DXGetShaderConstantTable stub).
 */
#include "d3d9_ctab.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Device shader constant register files (SM 3.0: VS 256c/16i/16b, PS 224c/16i/16b)
 * ============================================================================ */
static float    g_vs_const_f[256][4];
static float    g_ps_const_f[224][4];
static int32_t  g_vs_const_i[16][4];
static int32_t  g_ps_const_i[16][4];
static uint32_t g_vs_const_b[16];
static uint32_t g_ps_const_b[16];

void dw8_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
    float (*dst)[4] = is_ps ? g_ps_const_f : g_vs_const_f;
    memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
}

void dw8_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
    int32_t (*dst)[4] = is_ps ? g_ps_const_i : g_vs_const_i;
    memcpy(dst[start_reg], data, (size_t)vec4_count * 16u);
}

void dw8_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    if (!data || count == 0) return;
    if (start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
    uint32_t *dst = is_ps ? g_ps_const_b : g_vs_const_b;
    memcpy(&dst[start_reg], data, (size_t)count * 4u);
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

void dw8_d3d9_set_max_frames(uint32_t max_frames) {
    g_d3d9_max_frames = max_frames;
}

uint32_t dw8_d3d9_get_frame_count(void) {
    return g_d3d9_frames;
}

void dw8_d3d9_print_stats(void) {
    fprintf(stderr,
            "[d3d9] Stats: frames=%u draws=%u textures=%u VBs=%u IBs=%u RTs=%u VS=%u PS=%u VDecls=%u\n",
            g_d3d9_frames, g_stat_draws, g_stat_tex, g_stat_vb, g_stat_ib,
            g_stat_rt, g_stat_vs, g_stat_ps, g_stat_vdecl);
    dw8_d3d9_ctab_print_stats();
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
DEF_OK_N(1) DEF_OK_N(2) DEF_OK_N(3) DEF_OK_N(4) DEF_OK_N(5)
DEF_OK_N(6) DEF_OK_N(7)
#undef DEF_OK_N

static void d3d_unknown_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t ppv  = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void d3d_unknown_addref(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void d3d_unknown_release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

/* ============================================================================
 * Synthetic D3D9 Resource COM objects (Buffer / Texture / Surface / Shader / etc.)
 * Guest layout:
 *   +0x00: vtbl
 *   +0x04: data_va (backing guest heap memory for Lock/LockRect)
 *   +0x08: data_size (bytes)
 *   +0x0C: width / length
 *   +0x10: height
 *   +0x14: format
 * ============================================================================ */
static uint32_t g_vtbl_surface = 0;
static uint32_t g_vtbl_texture = 0;
static uint32_t g_vtbl_buffer  = 0;
static uint32_t g_vtbl_shader  = 0;
static uint32_t g_vtbl_d3d9    = 0;
static uint32_t g_vtbl_device  = 0;

static uint32_t alloc_d3d_res(uint32_t vtbl, uint32_t backing_bytes, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t obj = dw8_com_alloc(32u);
    uint32_t buf = backing_bytes ? dw8_heap_alloc(backing_bytes, 1) : 0;
    wr32(obj + 0x00, vtbl);
    wr32(obj + 0x04, buf);
    wr32(obj + 0x08, backing_bytes);
    wr32(obj + 0x0C, w);
    wr32(obj + 0x10, h);
    wr32(obj + 0x14, fmt);
    return obj;
}

/* IDirect3DSurface9::GetDesc (12): (this, pDesc) */
static void surf_GetDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t desc = DW8_ARG(c, 1);
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14)); /* Format */
        wr32(desc + 4,  1u);                /* D3DRTYPE_SURFACE */
        wr32(desc + 24, rd32(self + 0x0C)); /* Width */
        wr32(desc + 28, rd32(self + 0x10)); /* Height */
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* IDirect3DSurface9::LockRect (13): (this, pLockedRect, pRect, Flags) */
static void surf_LockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t lr   = DW8_ARG(c, 1);
    uint32_t w    = rd32(self + 0x0C);
    uint32_t buf  = rd32(self + 0x04);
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

static uint32_t get_surface_vtbl(void) {
    if (g_vtbl_surface) return g_vtbl_surface;
    static const dw8_shim_fn fns[17] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_ok_2,            /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_ok_1,            /* 10 GetType(1) */
        d3d_ok_3,            /* 11 GetContainer(3) */
        surf_GetDesc,        /* 12 GetDesc(2) */
        surf_LockRect,       /* 13 LockRect(4) */
        d3d_ok_1,            /* 14 UnlockRect(1) */
        d3d_ok_2,            /* 15 GetDC(2) */
        d3d_ok_2,            /* 16 ReleaseDC(2) */
    };
    g_vtbl_surface = dw8_com_build_vtable("IDirect3DSurface9", NULL, fns, 17);
    return g_vtbl_surface;
}

/* IDirect3DTexture9::GetLevelDesc (17): (this, Level, pDesc) */
static void tex_GetLevelDesc(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t desc = DW8_ARG(c, 2);
    if (desc) {
        memset(DW8_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  3u); /* D3DRTYPE_TEXTURE */
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IDirect3DTexture9::GetSurfaceLevel (18): (this, Level, ppSurfaceLevel) */
static void tex_GetSurfaceLevel(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t out  = DW8_ARG(c, 2);
    if (out) {
        uint32_t s = alloc_d3d_res(get_surface_vtbl(), 0,
                                   rd32(self + 0x0C), rd32(self + 0x10), rd32(self + 0x14));
        wr32(out, s);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IDirect3DTexture9::LockRect (19): (this, Level, pLockedRect, pRect, Flags) */
static void tex_LockRect(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t lr   = DW8_ARG(c, 2);
    uint32_t w    = rd32(self + 0x0C);
    uint32_t buf  = rd32(self + 0x04);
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

static uint32_t get_texture_vtbl(void) {
    if (g_vtbl_texture) return g_vtbl_texture;
    static const dw8_shim_fn fns[22] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_ok_2,            /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_ok_1,            /* 10 GetType(1) */
        d3d_ok_2,            /* 11 SetLOD(2) */
        d3d_ok_1,            /* 12 GetLOD(1) */
        d3d_ok_1,            /* 13 GetLevelCount(1) */
        d3d_ok_2,            /* 14 SetAutoGenFilterType(2) */
        d3d_ok_1,            /* 15 GetAutoGenFilterType(1) */
        d3d_ok_1,            /* 16 GenerateMipSubLevels(1) */
        tex_GetLevelDesc,    /* 17 GetLevelDesc(3) */
        tex_GetSurfaceLevel, /* 18 GetSurfaceLevel(3) */
        tex_LockRect,        /* 19 LockRect(5) */
        d3d_ok_2,            /* 20 UnlockRect(2) */
        d3d_ok_2,            /* 21 AddDirtyRect(2) */
    };
    g_vtbl_texture = dw8_com_build_vtable("IDirect3DTexture9", NULL, fns, 22);
    return g_vtbl_texture;
}

/* IDirect3DVertexBuffer9 / IndexBuffer9::Lock (11): (this, OffsetToLock, SizeToLock, ppbData, Flags) */
static void buf_Lock(CPU *c) {
    uint32_t self   = DW8_ARG(c, 0);
    uint32_t offset = DW8_ARG(c, 1);
    uint32_t size   = DW8_ARG(c, 2);
    uint32_t ppdata = DW8_ARG(c, 3);
    uint32_t buf    = rd32(self + 0x04);
    uint32_t bsz    = rd32(self + 0x08);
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

static uint32_t get_buffer_vtbl(void) {
    if (g_vtbl_buffer) return g_vtbl_buffer;
    static const dw8_shim_fn fns[14] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_ok_2,            /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_ok_1,            /* 10 GetType(1) */
        buf_Lock,            /* 11 Lock(5) */
        d3d_ok_1,            /* 12 Unlock(1) */
        d3d_ok_2,            /* 13 GetDesc(2) */
    };
    g_vtbl_buffer = dw8_com_build_vtable("IDirect3DBuffer9", NULL, fns, 14);
    return g_vtbl_buffer;
}

static uint32_t get_shader_vtbl(void) {
    if (g_vtbl_shader) return g_vtbl_shader;
    static const dw8_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_ok_2, d3d_ok_3, d3d_ok_2, d3d_ok_2, d3d_ok_1
    };
    g_vtbl_shader = dw8_com_build_vtable("IDirect3DShaderOrDecl9", NULL, fns, 8);
    return g_vtbl_shader;
}

/* Device shader constant setters/getters wired to shared register file */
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

static void dev_CreateTexture(CPU *c) {
    uint32_t w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 5), out = DW8_ARG(c, 7);
    if (out) wr32(out, alloc_d3d_res(get_texture_vtbl(), 0, w, h, fmt));
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateVolumeTexture(CPU *c) {
    uint32_t out = DW8_ARG(c, 8);
    if (out) wr32(out, alloc_d3d_res(get_texture_vtbl(), 0, 64, 64, 21));
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 10, DW8_S_OK);
}
static void dev_CreateCubeTexture(CPU *c) {
    uint32_t out = DW8_ARG(c, 6);
    if (out) wr32(out, alloc_d3d_res(get_texture_vtbl(), 0, 64, 64, 21));
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
}
static void dev_CreateVertexBuffer(CPU *c) {
    uint32_t len = DW8_ARG(c, 1), out = DW8_ARG(c, 5);
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
    __atomic_fetch_add(&g_stat_vb, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_CreateIndexBuffer(CPU *c) {
    uint32_t len = DW8_ARG(c, 1), out = DW8_ARG(c, 5);
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
    __atomic_fetch_add(&g_stat_ib, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_CreateRenderTarget(CPU *c) {
    uint32_t w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 3), out = DW8_ARG(c, 7);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateDepthStencilSurface(CPU *c) {
    uint32_t w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 3), out = DW8_ARG(c, 7);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 9, DW8_S_OK);
}
static void dev_CreateOffscreenPlainSurface(CPU *c) {
    uint32_t w = DW8_ARG(c, 1), h = DW8_ARG(c, 2), fmt = DW8_ARG(c, 3), out = DW8_ARG(c, 5);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}
static void dev_GetBackBuffer(CPU *c) {
    uint32_t out = DW8_ARG(c, 4);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 22));
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}
static void dev_GetRenderTarget(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 22));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_GetDepthStencilSurface(CPU *c) {
    uint32_t out = DW8_ARG(c, 1);
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1280, 720, 75));
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}
static void dev_CreateStateBlock(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_CreateVertexDeclaration(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    __atomic_fetch_add(&g_stat_vdecl, 1u, __ATOMIC_RELAXED);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_CreateVertexShader(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    uint32_t n = __atomic_add_fetch(&g_stat_vs, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) {
        fprintf(stderr, "[d3d9] CreateVertexShader #%u (func=0x%08X)\n", n, DW8_ARG(c, 1));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_CreatePixelShader(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    uint32_t n = __atomic_add_fetch(&g_stat_ps, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) {
        fprintf(stderr, "[d3d9] CreatePixelShader #%u (func=0x%08X)\n", n, DW8_ARG(c, 1));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_CreateQuery(CPU *c) {
    uint32_t out = DW8_ARG(c, 2);
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void dev_DrawPrimitive(CPU *c)          { __atomic_fetch_add(&g_stat_draws, 1u, __ATOMIC_RELAXED); DW8_RET_STDCALL(c, 4, DW8_S_OK); }
static void dev_DrawIndexedPrimitive(CPU *c)   { __atomic_fetch_add(&g_stat_draws, 1u, __ATOMIC_RELAXED); DW8_RET_STDCALL(c, 7, DW8_S_OK); }
static void dev_DrawPrimitiveUP(CPU *c)        { __atomic_fetch_add(&g_stat_draws, 1u, __ATOMIC_RELAXED); DW8_RET_STDCALL(c, 5, DW8_S_OK); }
static void dev_DrawIndexedPrimitiveUP(CPU *c) { __atomic_fetch_add(&g_stat_draws, 1u, __ATOMIC_RELAXED); DW8_RET_STDCALL(c, 9, DW8_S_OK); }
static void dev_GetAvailableTextureMem(CPU *c) {
    DW8_RET_STDCALL(c, 1, 512u * 1024u * 1024u);
}
static void dev_Present(CPU *c) {
    uint32_t frame = __atomic_add_fetch(&g_d3d9_frames, 1u, __ATOMIC_RELAXED);
    if (frame <= 10 || (frame % 60) == 0 || (g_d3d9_max_frames && frame >= g_d3d9_max_frames)) {
        fprintf(stderr, "[d3d9] IDirect3DDevice9::Present() frame #%u (draws=%u tex=%u vb=%u ib=%u vs=%u ps=%u)\n",
                frame, g_stat_draws, g_stat_tex, g_stat_vb, g_stat_ib, g_stat_vs, g_stat_ps);
    }
    if (g_d3d9_max_frames > 0 && frame >= g_d3d9_max_frames) {
        dw8_d3d9_print_stats();
        fprintf(stderr, "[host] Reached --max-frames %u cleanly; exiting with code 0.\n", g_d3d9_max_frames);
        fflush(stderr);
        exit(0);
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static uint32_t get_device_vtbl(void) {
    if (g_vtbl_device) return g_vtbl_device;
    static const dw8_shim_fn fns[119] = {
        d3d_unknown_qi,                 /* 0   QueryInterface(3) */
        d3d_unknown_addref,             /* 1   AddRef(1) */
        d3d_unknown_release,            /* 2   Release(1) */
        d3d_ok_1,                       /* 3   TestCooperativeLevel(1) */
        dev_GetAvailableTextureMem,     /* 4   GetAvailableTextureMem(1) */
        d3d_ok_1,                       /* 5   EvictManagedResources(1) */
        d3d_ok_2,                       /* 6   GetDirect3D(2) */
        dev_GetDeviceCaps,              /* 7   GetDeviceCaps(2) */
        d3d_ok_3,                       /* 8   GetDisplayMode(3) */
        d3d_ok_2,                       /* 9   GetCreationParameters(2) */
        d3d_ok_4,                       /* 10  SetCursorProperties(4) */
        d3d_ok_4,                       /* 11  SetCursorPosition(4) */
        d3d_ok_2,                       /* 12  ShowCursor(2) */
        d3d_ok_3,                       /* 13  CreateAdditionalSwapChain(3) */
        d3d_ok_3,                       /* 14  GetSwapChain(3) */
        d3d_ok_1,                       /* 15  GetNumberOfSwapChains(1) */
        d3d_ok_2,                       /* 16  Reset(2) */
        dev_Present,                    /* 17  Present(5) */
        dev_GetBackBuffer,              /* 18  GetBackBuffer(5) */
        d3d_ok_3,                       /* 19  GetRasterStatus(3) */
        d3d_ok_2,                       /* 20  SetDialogBoxMode(2) */
        d3d_ok_4,                       /* 21  SetGammaRamp(4) */
        d3d_ok_3,                       /* 22  GetGammaRamp(3) */
        dev_CreateTexture,              /* 23  CreateTexture(9) */
        dev_CreateVolumeTexture,        /* 24  CreateVolumeTexture(10) */
        dev_CreateCubeTexture,          /* 25  CreateCubeTexture(8) */
        dev_CreateVertexBuffer,         /* 26  CreateVertexBuffer(7) */
        dev_CreateIndexBuffer,          /* 27  CreateIndexBuffer(7) */
        dev_CreateRenderTarget,         /* 28  CreateRenderTarget(9) */
        dev_CreateDepthStencilSurface,  /* 29  CreateDepthStencilSurface(9) */
        d3d_ok_5,                       /* 30  UpdateSurface(5) */
        d3d_ok_3,                       /* 31  UpdateTexture(3) */
        d3d_ok_3,                       /* 32  GetRenderTargetData(3) */
        d3d_ok_3,                       /* 33  GetFrontBufferData(3) */
        d3d_ok_6,                       /* 34  StretchRect(6) */
        d3d_ok_4,                       /* 35  ColorFill(4) */
        dev_CreateOffscreenPlainSurface,/* 36  CreateOffscreenPlainSurface(7) */
        d3d_ok_3,                       /* 37  SetRenderTarget(3) */
        dev_GetRenderTarget,            /* 38  GetRenderTarget(3) */
        d3d_ok_2,                       /* 39  SetDepthStencilSurface(2) */
        dev_GetDepthStencilSurface,     /* 40  GetDepthStencilSurface(2) */
        d3d_ok_1,                       /* 41  BeginScene(1) */
        d3d_ok_1,                       /* 42  EndScene(1) */
        d3d_ok_7,                       /* 43  Clear(7) */
        d3d_ok_3,                       /* 44  SetTransform(3) */
        d3d_ok_3,                       /* 45  GetTransform(3) */
        d3d_ok_3,                       /* 46  MultiplyTransform(3) */
        d3d_ok_2,                       /* 47  SetViewport(2) */
        d3d_ok_2,                       /* 48  GetViewport(2) */
        d3d_ok_2,                       /* 49  SetMaterial(2) */
        d3d_ok_2,                       /* 50  GetMaterial(2) */
        d3d_ok_3,                       /* 51  SetLight(3) */
        d3d_ok_3,                       /* 52  GetLight(3) */
        d3d_ok_3,                       /* 53  LightEnable(3) */
        d3d_ok_3,                       /* 54  GetLightEnable(3) */
        d3d_ok_3,                       /* 55  SetClipPlane(3) */
        d3d_ok_3,                       /* 56  GetClipPlane(3) */
        d3d_ok_3,                       /* 57  SetRenderState(3) */
        d3d_ok_3,                       /* 58  GetRenderState(3) */
        dev_CreateStateBlock,           /* 59  CreateStateBlock(3) */
        d3d_ok_1,                       /* 60  BeginStateBlock(1) */
        d3d_ok_2,                       /* 61  EndStateBlock(2) */
        d3d_ok_2,                       /* 62  SetClipStatus(2) */
        d3d_ok_2,                       /* 63  GetClipStatus(2) */
        d3d_ok_3,                       /* 64  GetTexture(3) */
        d3d_ok_3,                       /* 65  SetTexture(3) */
        d3d_ok_4,                       /* 66  GetTextureStageState(4) */
        d3d_ok_4,                       /* 67  SetTextureStageState(4) */
        d3d_ok_4,                       /* 68  GetSamplerState(4) */
        d3d_ok_4,                       /* 69  SetSamplerState(4) */
        d3d_ok_2,                       /* 70  ValidateDevice(2) */
        d3d_ok_3,                       /* 71  SetPaletteEntries(3) */
        d3d_ok_3,                       /* 72  GetPaletteEntries(3) */
        d3d_ok_2,                       /* 73  SetCurrentTexturePalette(2) */
        d3d_ok_2,                       /* 74  GetCurrentTexturePalette(2) */
        d3d_ok_2,                       /* 75  SetScissorRect(2) */
        d3d_ok_2,                       /* 76  GetScissorRect(2) */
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
        d3d_ok_2,                       /* 87  SetVertexDeclaration(2) */
        d3d_ok_2,                       /* 88  GetVertexDeclaration(2) */
        d3d_ok_2,                       /* 89  SetFVF(2) */
        d3d_ok_2,                       /* 90  GetFVF(2) */
        dev_CreateVertexShader,         /* 91  CreateVertexShader(3) */
        d3d_ok_2,                       /* 92  SetVertexShader(2) */
        d3d_ok_2,                       /* 93  GetVertexShader(2) */
        dev_SetVSConstF,                /* 94  SetVertexShaderConstantF(4) */
        dev_GetVSConstF,                /* 95  GetVertexShaderConstantF(4) */
        dev_SetVSConstI,                /* 96  SetVertexShaderConstantI(4) */
        dev_GetVSConstI,                /* 97  GetVertexShaderConstantI(4) */
        dev_SetVSConstB,                /* 98  SetVertexShaderConstantB(4) */
        dev_GetVSConstB,                /* 99  GetVertexShaderConstantB(4) */
        d3d_ok_5,                       /* 100 SetStreamSource(5) */
        d3d_ok_5,                       /* 101 GetStreamSource(5) */
        d3d_ok_3,                       /* 102 SetStreamSourceFreq(3) */
        d3d_ok_3,                       /* 103 GetStreamSourceFreq(3) */
        d3d_ok_2,                       /* 104 SetIndices(2) */
        d3d_ok_2,                       /* 105 GetIndices(2) */
        dev_CreatePixelShader,          /* 106 CreatePixelShader(3) */
        d3d_ok_2,                       /* 107 SetPixelShader(2) */
        d3d_ok_2,                       /* 108 GetPixelShader(2) */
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
 * Shared D3DCAPS9 filler (plausible SM 3.0 hardware caps)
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
    fill_d3dcaps9(DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* ============================================================================
 * IDirect3D9 (17 vtable slots)
 * ============================================================================ */
static void d3d9_GetAdapterCount(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

static void d3d9_GetAdapterIdentifier(CPU *c) {
    uint32_t id_va = DW8_ARG(c, 3);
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
    DW8_RET_STDCALL(c, 3, 2u); /* 1280x720 and 1920x1080 */
}

static void d3d9_EnumAdapterModes(CPU *c) {
    uint32_t fmt   = DW8_ARG(c, 2);
    uint32_t mode  = DW8_ARG(c, 3);
    uint32_t pmode = DW8_ARG(c, 4);
    if (pmode) {
        wr32(pmode + 0,  mode == 0 ? 1280u : 1920u);
        wr32(pmode + 4,  mode == 0 ? 720u  : 1080u);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, fmt ? fmt : 22u); /* D3DFMT_X8R8G8B8 */
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void d3d9_GetAdapterDisplayMode(CPU *c) {
    uint32_t pmode = DW8_ARG(c, 2);
    if (pmode) {
        wr32(pmode + 0,  1280u);
        wr32(pmode + 4,  720u);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, 22u); /* D3DFMT_X8R8G8B8 */
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void d3d9_CheckDeviceMultiSampleType(CPU *c) {
    uint32_t pq = DW8_ARG(c, 6);
    if (pq) wr32(pq, 1u);
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}

static void d3d9_GetDeviceCaps(CPU *c) {
    fill_d3dcaps9(DW8_ARG(c, 3));
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static void d3d9_GetAdapterMonitor(CPU *c) {
    DW8_RET_STDCALL(c, 2, 0x00010001u);
}

static void d3d9_CreateDevice(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 3);
    uint32_t pp   = DW8_ARG(c, 5);
    uint32_t out  = DW8_ARG(c, 6);
    uint32_t w = pp ? rd32(pp + 0) : 1280u;
    uint32_t h = pp ? rd32(pp + 4) : 720u;
    uint32_t dev = alloc_d3d_res(get_device_vtbl(), 0, w, h, 22u);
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
        d3d_unknown_qi,                 /* 0  QueryInterface(3) */
        d3d_unknown_addref,             /* 1  AddRef(1) */
        d3d_unknown_release,            /* 2  Release(1) */
        d3d_ok_2,                       /* 3  RegisterSoftwareDevice(2) */
        d3d9_GetAdapterCount,           /* 4  GetAdapterCount(1) */
        d3d9_GetAdapterIdentifier,      /* 5  GetAdapterIdentifier(4) */
        d3d9_GetAdapterModeCount,       /* 6  GetAdapterModeCount(3) */
        d3d9_EnumAdapterModes,          /* 7  EnumAdapterModes(5) */
        d3d9_GetAdapterDisplayMode,     /* 8  GetAdapterDisplayMode(3) */
        d3d_ok_6,                       /* 9  CheckDeviceType(6) */
        d3d_ok_7,                       /* 10 CheckDeviceFormat(7) */
        d3d9_CheckDeviceMultiSampleType,/* 11 CheckDeviceMultiSampleType(7) */
        d3d_ok_6,                       /* 12 CheckDepthStencilMatch(6) */
        d3d_ok_5,                       /* 13 CheckDeviceFormatConversion(5) */
        d3d9_GetDeviceCaps,             /* 14 GetDeviceCaps(4) */
        d3d9_GetAdapterMonitor,         /* 15 GetAdapterMonitor(2) */
        d3d9_CreateDevice,              /* 16 CreateDevice(7) */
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
    fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> IDirect3D9 0x%08X\n", sdk_ver, obj);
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
