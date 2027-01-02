/*
 * host_pc/smoke_test.c
 *
 * Standalone runtime & PE loader verification harness (does not require
 * libdw8_lifted.a; provides a small stub lifted table).
 */
#define _POSIX_C_SOURCE 200809L
#ifndef __has_feature
#define __has_feature(x) 0
#endif

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/hooks/dw8_hooks.h"
#include "../runtime/d3d9_bridge/ui_glyphs.h"
#include "../runtime/win32/win32_common.h"
#include "../runtime/win32/archive_vfs.h"
#ifdef DW8_ENABLE_KTGL_HOOK
#include "../runtime/ktgl_hook/ktgl_hook.h"
#endif
#ifdef DW8_HAVE_Y700_SCHED
#include "../runtime/sched/dw8_sched.h"
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
#include "../runtime/sched/dw8_telemetry.h"
#endif
/* seh_unwinder.h lives in runtime/win32 (weak so standalone M0 qemu harness links without M1 seh_unwinder.c) */
#include "../runtime/win32/seh_unwinder.h"
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern int      dw8_seh_is_safeseh_enabled(void);
__attribute__((weak)) extern uint32_t dw8_seh_get_safeseh_count(void);
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

extern void     dw8_d3d9_get_state_filter_stats(uint64_t *out_calls, uint64_t *out_hits);
extern void     dw8_d3d9_shutdown(void);
extern uint32_t dw8_d3d9_get_glyph_tagged_count(void);
extern uint32_t dw8_d3d9_get_glyph_overflow_count(void);
extern uint64_t dw8_d3d9_get_state_cache_epoch(void);
extern int32_t  dw8_d3d9_test_glyph_tag_get(uint32_t tex_va);
extern void     dw8_d3d9_test_glyph_tag_set(uint32_t tex_va, int32_t spr);
extern void     dw8_d3d9_test_glyph_tag_scrub(uint32_t tex_va);
extern uint32_t dw8_d3d9_test_glyph_ovf_slot(uint32_t tex_va);
extern uint32_t dw8_d3d9_test_glyph_ovf_raw_va(uint32_t slot);
extern int      dw8_d3d9_test_glyph_ovf_warned(void);
extern void     dw8_d3d9_test_glyph_tag_clear_all(void);
extern void     dw8_d3d9_test_set_glyph_id_cb(int (*cb)(uint32_t, uint32_t, uint32_t, const void *));

/* ---- Stub lifted function table for standalone smoke testing ---- */
static uint32_t g_microtask_sum = 0;

static void stub_microtask(CPU *c) {
    /* __cdecl void microtask(uint32_t a, uint32_t b) */
    uint32_t a = DW8_ARG(c, 0);
    uint32_t b = DW8_ARG(c, 1);
    __atomic_store_n(&g_microtask_sum, a + b, __ATOMIC_RELEASE);
    DW8_RET_CDECL_VOID(c);
}

/* Multi-threaded VCOMP100 verification state */
static uint32_t g_mt_static_tibs[8];
static uint32_t g_mt_static_participants = 0;
static uint32_t g_mt_dyn_chunk_errors = 0;
static uint32_t g_mt_dyn_barrier_errors = 0;

static void stub_vcomp_mt_static(CPU *c) {
    /* __cdecl void mt_static(uint32_t counts_va, uint32_t total_iters) */
    uint32_t counts_va   = DW8_ARG(c, 0);
    uint32_t total_iters = DW8_ARG(c, 1);

    /* Record participating worker TIB (verifying private TIB/stack per worker) */
    uint32_t slot = __atomic_fetch_add(&g_mt_static_participants, 1u, __ATOMIC_SEQ_CST);
    if (slot < 8u) {
        g_mt_static_tibs[slot] = c->fs_base;
    }

    /* Overwrite stack arg1 in place (mimics Launch.exe 0x009ccff0 invariant!) */
    wr32(c->esp + 8u, 0xDEADBEEFu);

    /* Reserve 16 bytes on private guest stack for {loops, start, stride} */
    uint32_t saved_esp = c->esp;
    c->esp -= 16u;
    uint32_t p_loops  = c->esp + 0u;
    uint32_t p_start  = c->esp + 4u;
    uint32_t p_stride = c->esp + 8u;

    /* _vcomp_for_static_init(0, total_iters-1, 1, 1, &loops, 0, &start, &stride, 0) */
    uint32_t iat_static_init = rd32(0x009D32C0u);
    uint32_t iat_static_end  = rd32(0x009D32BCu);
    uint32_t iat_barrier     = rd32(0x009D32ACu);

    push32(c, 0u);                  /* p_last_chunk */
    push32(c, p_stride);            /* p_stride */
    push32(c, p_start);             /* p_start */
    push32(c, 0u);                  /* p_begin */
    push32(c, p_loops);             /* p_loops */
    push32(c, 1u);                  /* chunk = 1 */
    push32(c, 1u);                  /* step = 1 */
    push32(c, total_iters - 1u);    /* last */
    push32(c, 0u);                  /* first */
    push32(c, 0x00401290u);
    dispatch(c, iat_static_init);
    c->esp += 36u;

    uint32_t loops  = rd32(p_loops);
    int32_t  idx    = (int32_t)rd32(p_start);
    int32_t  stride = (int32_t)rd32(p_stride);
    for (uint32_t k = 0; k < loops; ++k) {
        if (idx >= 0 && (uint32_t)idx < total_iters) {
            atomic_xadd32(counts_va + (uint32_t)idx * 4u, 1u);
        }
        idx += stride;
    }

    push32(c, 0x00401294u);
    dispatch(c, iat_static_end);

    push32(c, 0x00401298u);
    dispatch(c, iat_barrier);

    c->esp = saved_esp;
    DW8_RET_CDECL_VOID(c);
}

static void stub_vcomp_mt_dynamic(CPU *c) {
    /* __cdecl void mt_dynamic(uint32_t counts_va, uint32_t phase2_va, uint32_t total_iters) */
    uint32_t counts_va   = DW8_ARG(c, 0);
    uint32_t phase2_va   = DW8_ARG(c, 1);
    uint32_t total_iters = DW8_ARG(c, 2);

    uint32_t saved_esp = c->esp;
    c->esp -= 16u;
    uint32_t p_idx = c->esp + 0u;
    uint32_t p_end = c->esp + 4u;

    uint32_t iat_dyn_init = rd32(0x009D32B4u);
    uint32_t iat_dyn_next = rd32(0x009D32B0u);
    uint32_t iat_barrier  = rd32(0x009D32ACu);

    /* _vcomp_for_dynamic_init(0x62, 0, total_iters - 1, 1, 1) */
    push32(c, 1u);                  /* chunk = 1 */
    push32(c, 1u);                  /* step = 1 */
    push32(c, total_iters - 1u);    /* last */
    push32(c, 0u);                  /* first */
    push32(c, 0x62u);               /* flags */
    push32(c, 0x004012A0u);
    dispatch(c, iat_dyn_init);
    c->esp += 20u;

    /* Overwrite stack arg2 in place (mimics Launch.exe 0x009ccf80 invariant!) */
    wr32(saved_esp + 12u, 0xBAD0C0DEu);

    for (;;) {
        push32(c, p_end);
        push32(c, p_idx);
        push32(c, 0x004012A4u);
        dispatch(c, iat_dyn_next);
        c->esp += 8u;
        if (c->eax == 0u) break;

        uint32_t cur = rd32(p_idx);
        uint32_t end = rd32(p_end);
        if (cur != end) {
            __atomic_fetch_add(&g_mt_dyn_chunk_errors, 1u, __ATOMIC_RELAXED);
        }
        if (cur < total_iters) {
            atomic_xadd32(counts_va + cur * 4u, 1u);
        }
    }

    /* Explicit team barrier before verifying all iterations completed */
    push32(c, 0x004012A8u);
    dispatch(c, iat_barrier);

    for (uint32_t i = 0; i < total_iters; ++i) {
        if (rd32(counts_va + i * 4u) != 1u) {
            __atomic_fetch_add(&g_mt_dyn_barrier_errors, 1u, __ATOMIC_RELAXED);
            break;
        }
    }
    atomic_xadd32(phase2_va, 1u);

    c->esp = saved_esp;
    DW8_RET_CDECL_VOID(c);
}

const dw8_func_entry_t g_dw8_lifted_funcs[] = {
    { 0x00401000u, stub_microtask },
    { 0x00401010u, stub_vcomp_mt_static },
    { 0x00401020u, stub_vcomp_mt_dynamic },
};
const uint32_t g_dw8_lifted_count = 3u;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s\n", (msg)); \
        return 1; \
    } else { \
        printf("[PASS] %s\n", (msg)); \
    } \
} while (0)

/* ---- WP-A1 (GAP-P0-01): D3D9 +0x1C header collision & 4-tier glyph LUT test ---- */
static uint64_t wp_a1_fnv1a64(uint32_t w, uint32_t h, uint32_t pitch, const void *px) {
    uint64_t hash = 0xCBF29CE484222325ULL;
    const uint8_t *rows = (const uint8_t *)px;
    uint32_t row_bytes = w * 4u;
    for (uint32_t y = 0u; y < h; ++y) {
        const uint8_t *p = rows + (size_t)y * (size_t)pitch;
        for (uint32_t x = 0u; x < row_bytes; ++x) {
            hash ^= (uint64_t)p[x];
            hash *= 0x100000001B3ULL;
        }
    }
    return hash;
}

static uint64_t g_wp_a1_target_hash = 0ull;
static int wp_a1_glyph_id_cb(uint32_t w, uint32_t h, uint32_t pitch, const void *px) {
    if (w == 32u && h == 32u && px != NULL) {
        uint64_t hval = wp_a1_fnv1a64(w, h, pitch, px);
        /* Match real Pack-7 #114 hash (0x4B55E2BB119DF1CEULL) or test sentinel hash */
        if (hval == 0x4B55E2BB119DF1CEULL || (g_wp_a1_target_hash != 0ull && hval == g_wp_a1_target_hash)) {
            return 114;
        }
    }
    return -1;
}

static uint64_t wp_a1_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int wp_a1_cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void wp_a1_release(CPU *c, uint32_t obj) {
    if (!obj) return;
    uint32_t fn = rd32(rd32(obj) + 2u * 4u);
    push32(c, obj);
    push32(c, 0x00401500u);
    dispatch(c, fn);
}

static uint32_t wp_a1_create_tex2d(CPU *c, uint32_t dev, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t out_va = dw8_heap_alloc(4u, 1);
    uint32_t fn = rd32(rd32(dev) + 23u * 4u);
    push32(c, 0u); push32(c, out_va); push32(c, 1u /* D3DPOOL_MANAGED */);
    push32(c, fmt); push32(c, 0u); push32(c, 1u); push32(c, h); push32(c, w);
    push32(c, dev); push32(c, 0x00401504u);
    dispatch(c, fn);
    uint32_t tex = rd32(out_va);
    dw8_heap_free(out_va);
    return tex;
}

static uint32_t wp_a1_create_voltex(CPU *c, uint32_t dev, uint32_t w, uint32_t h, uint32_t depth, uint32_t fmt) {
    uint32_t out_va = dw8_heap_alloc(4u, 1);
    uint32_t fn = rd32(rd32(dev) + 24u * 4u);
    push32(c, 0u); push32(c, out_va); push32(c, 1u /* D3DPOOL_MANAGED */);
    push32(c, fmt); push32(c, 0u); push32(c, 1u); push32(c, depth); push32(c, h); push32(c, w);
    push32(c, dev); push32(c, 0x00401508u);
    dispatch(c, fn);
    uint32_t vt = rd32(out_va);
    dw8_heap_free(out_va);
    return vt;
}

static uint32_t wp_a1_create_cubetex(CPU *c, uint32_t dev, uint32_t edge, uint32_t fmt) {
    uint32_t out_va = dw8_heap_alloc(4u, 1);
    uint32_t fn = rd32(rd32(dev) + 25u * 4u);
    push32(c, 0u); push32(c, out_va); push32(c, 1u /* D3DPOOL_MANAGED */);
    push32(c, fmt); push32(c, 0u); push32(c, 1u); push32(c, edge);
    push32(c, dev); push32(c, 0x0040150Cu);
    dispatch(c, fn);
    uint32_t ct = rd32(out_va);
    dw8_heap_free(out_va);
    return ct;
}

static uint32_t wp_a1_vol_get_depth(CPU *c, uint32_t vt, uint32_t level) {
    uint32_t desc_va = dw8_heap_alloc(32u, 1);
    uint32_t fn = rd32(rd32(vt) + 17u * 4u);
    push32(c, desc_va); push32(c, level); push32(c, vt);
    push32(c, 0x00401510u);
    dispatch(c, fn);
    uint32_t depth = rd32(desc_va + 24u);
    dw8_heap_free(desc_va);
    return depth;
}

static void wp_a1_update_tex(CPU *c, uint32_t dev, uint32_t src, uint32_t dst) {
    uint32_t fn = rd32(rd32(dev) + 31u * 4u);
    push32(c, dst); push32(c, src); push32(c, dev);
    push32(c, 0x00401514u);
    dispatch(c, fn);
}

static void wp_a1_set_tex(CPU *c, uint32_t dev, uint32_t stage, uint32_t tex) {
    uint32_t fn = rd32(rd32(dev) + 65u * 4u);
    push32(c, tex); push32(c, stage); push32(c, dev);
    push32(c, 0x00401518u);
    dispatch(c, fn);
}

static uint32_t wp_a1_get_tex(CPU *c, uint32_t dev, uint32_t stage) {
    uint32_t out_va = dw8_heap_alloc(4u, 1);
    uint32_t fn = rd32(rd32(dev) + 64u * 4u);
    push32(c, out_va); push32(c, stage); push32(c, dev);
    push32(c, 0x0040151Cu);
    dispatch(c, fn);
    uint32_t tex = rd32(out_va);
    dw8_heap_free(out_va);
    return tex;
}

static void wp_a1_fill_and_unlock_tex2d(CPU *c, uint32_t tex, uint32_t w, uint32_t h, uint8_t pattern) {
    uint32_t lr_va = dw8_heap_alloc(8u, 1);
    uint32_t fn_lock   = rd32(rd32(tex) + 19u * 4u);
    uint32_t fn_unlock = rd32(rd32(tex) + 20u * 4u);
    push32(c, 0u); push32(c, 0u); push32(c, lr_va); push32(c, 0u); push32(c, tex);
    push32(c, 0x00401520u);
    dispatch(c, fn_lock);
    uint32_t pitch = rd32(lr_va + 0u);
    uint32_t bits  = rd32(lr_va + 4u);
    dw8_heap_free(lr_va);
    if (bits != 0u) {
        for (uint32_t y = 0u; y < h; ++y) {
            memset(DW8_PTR(bits + y * pitch), (int)(pattern ? (pattern + (y & 7u)) : 0u), (size_t)w * 4u);
        }
    }
    push32(c, 0u); push32(c, tex);
    push32(c, 0x00401524u);
    dispatch(c, fn_unlock);
}

static void wp_a1_reset_dev(CPU *c, uint32_t dev) {
    uint32_t pp_va = dw8_heap_alloc(64u, 1);
    wr32(pp_va + 0x00u, 320u);
    wr32(pp_va + 0x04u, 240u);
    wr32(pp_va + 0x08u, 21u);
    wr32(pp_va + 0x0Cu, 1u);
    wr32(pp_va + 0x20u, 1u); /* windowed */
    wr32(pp_va + 0x24u, 1u); /* EnableAutoDepthStencil */
    wr32(pp_va + 0x28u, 75u);
    uint32_t fn = rd32(rd32(dev) + 16u * 4u);
    push32(c, pp_va); push32(c, dev);
    push32(c, 0x00401528u);
    dispatch(c, fn);
    dw8_heap_free(pp_va);
}

static int test_d3d9_com_header_no_glyph_collision(CPU *cpu, uint32_t dev_obj) {
    printf("=== WP-A1: test_d3d9_com_header_no_glyph_collision ===\n");
    uint32_t esp0 = cpu->esp;
    int saved_layout = dw8_ui_get_glyph_layout();
    dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_XBOX);
    dw8_d3d9_test_glyph_tag_clear_all();
    CHECK(dw8_d3d9_get_glyph_tagged_count() == 0u && dw8_d3d9_get_glyph_overflow_count() == 0u,
          "WP-A1 init: glyph LUT and overflow counts are 0");

    /* Group 1: VolumeTexture boundary depths (114 / 128 / 160) */
    const uint32_t test_depths[3] = {114u, 128u, 160u};
    uint32_t vts[3] = {0u, 0u, 0u};
    for (int i = 0; i < 3; ++i) {
        vts[i] = wp_a1_create_voltex(cpu, dev_obj, 8u, 8u, test_depths[i], 21u);
        wp_a1_set_tex(cpu, dev_obj, 0u, vts[i]);
        uint32_t got = wp_a1_get_tex(cpu, dev_obj, 0u);
        uint32_t d = wp_a1_vol_get_depth(cpu, vts[i], 0u);
        wp_a1_release(cpu, got);
        CHECK(vts[i] != 0u && got == vts[i] && d == test_depths[i] &&
              dw8_d3d9_test_glyph_tag_get(vts[i]) == -1,
              "WP-A1 G1: VolumeTexture depth 114/128/160 not misidentified as Pack-7 glyph");
    }

    /* Group 2: dev_UpdateTexture cross-type isolation */
    uint32_t vt64 = wp_a1_create_voltex(cpu, dev_obj, 8u, 8u, 64u, 21u);
    uint32_t t2d  = wp_a1_create_tex2d(cpu, dev_obj, 32u, 32u, 21u);
    wp_a1_update_tex(cpu, dev_obj, vts[1] /* depth=128 */, vt64);
    CHECK(wp_a1_vol_get_depth(cpu, vt64, 0u) == 64u && rd32(vt64 + 0x1Cu) == 64u,
          "WP-A1 G2a: UpdateTexture(voltex_128, voltex_64) preserves depth 64");
    wp_a1_update_tex(cpu, dev_obj, vts[1] /* depth=128 */, t2d);
    CHECK(rd32(t2d + 0x1Cu) == 0xFFFFFFFFu &&
          dw8_d3d9_test_glyph_tag_get(t2d) == -1 &&
          dw8_d3d9_get_glyph_tagged_count() == 0u,
          "WP-A1 G2b: UpdateTexture(voltex_128, tex2d_32x32) does not taint tex2d");

    /* Group 3: CubeTexture immunity */
    uint32_t cube = wp_a1_create_cubetex(cpu, dev_obj, 16u, 21u);
    CHECK(rd32(cube + 0x1Cu) == 0xFFFFFFFFu, "WP-A1 G3a: CubeTexture +0x1C starts at 0xFFFFFFFF");
    wp_a1_update_tex(cpu, dev_obj, vts[1] /* depth=128 */, cube);
    CHECK(rd32(cube + 0x1Cu) == 0xFFFFFFFFu && dw8_d3d9_test_glyph_tag_get(cube) == -1,
          "WP-A1 G3b: UpdateTexture(voltex_128, cube) does not corrupt CubeTexture +0x1C");

    /* Group 4: Pack-7 #114 Texture2D replacement, dev_Reset retention, and g_sc.epoch bump */
    uint8_t zero_buf[32u * 32u * 4u];
    uint8_t pat_buf[32u * 32u * 4u];
    memset(zero_buf, 0, sizeof(zero_buf));
    for (uint32_t y = 0u; y < 32u; ++y) {
        memset(pat_buf + y * 128u, (int)(0xA0u + (y & 7u)), 128u);
    }
    CHECK(dw8_ui_identify_pack7_tex(32u, 32u, 128u, zero_buf) == -1,
          "WP-A1 G4a: Real dw8_ui_identify_pack7_tex rejects zeroed 32x32 texture");

    g_wp_a1_target_hash = wp_a1_fnv1a64(32u, 32u, 128u, pat_buf);
    dw8_d3d9_test_set_glyph_id_cb(wp_a1_glyph_id_cb);
    uint64_t ep0 = dw8_d3d9_get_state_cache_epoch();
    wp_a1_fill_and_unlock_tex2d(cpu, t2d, 32u, 32u, 0xA0u);
    uint64_t ep1 = dw8_d3d9_get_state_cache_epoch();
    CHECK(rd32(t2d + 0x1Cu) == 0xFFFFFFFFu &&
          dw8_d3d9_get_glyph_tagged_count() == 1u &&
          dw8_d3d9_test_glyph_tag_get(t2d) == 114 &&
          ep1 > ep0,
          "WP-A1 G4b: Pack-7 #114 unlock keeps +0x1C==0xFFFFFFFF, sets LUT tag=114, bumps g_sc.epoch");

    /* Verify Texture2D -> VolumeTexture/CubeTexture cross-type UpdateTexture ignores tagged src */
    wp_a1_update_tex(cpu, dev_obj, t2d, vt64);
    wp_a1_update_tex(cpu, dev_obj, t2d, cube);
    CHECK(wp_a1_vol_get_depth(cpu, vt64, 0u) == 64u &&
          rd32(cube + 0x1Cu) == 0xFFFFFFFFu &&
          dw8_d3d9_test_glyph_tag_get(vt64) == -1 &&
          dw8_d3d9_test_glyph_tag_get(cube) == -1,
          "WP-A1 G2c/G3c: UpdateTexture(tagged tex2d -> vol/cube) does not leak glyph tag");

    /* Verify Texture2D -> Texture2D copies tag via side-table (not +0x1C), and vol->tex2d scrubs dst */
    uint32_t t2d_dst = wp_a1_create_tex2d(cpu, dev_obj, 32u, 32u, 21u);
    wp_a1_update_tex(cpu, dev_obj, t2d, t2d_dst);
    CHECK(rd32(t2d_dst + 0x1Cu) == 0xFFFFFFFFu &&
          dw8_d3d9_test_glyph_tag_get(t2d_dst) == 114 &&
          dw8_d3d9_get_glyph_tagged_count() == 2u,
          "WP-A1 G2d: UpdateTexture(tex2d -> tex2d) copies tag via LUT while +0x1C stays 0xFFFFFFFF");
    wp_a1_update_tex(cpu, dev_obj, vts[1], t2d_dst);
    CHECK(dw8_d3d9_test_glyph_tag_get(t2d_dst) == -1 &&
          dw8_d3d9_get_glyph_tagged_count() == 1u,
          "WP-A1 G2e: UpdateTexture(voltex_128 -> tagged tex2d) scrubs dst tag cleanly");

    wp_a1_set_tex(cpu, dev_obj, 0u, t2d);
    uint32_t rep = wp_a1_get_tex(cpu, dev_obj, 0u);
    wp_a1_release(cpu, rep);
    CHECK(rep != 0u && rep != t2d,
          "WP-A1 G4c: SetTexture/GetTexture replaces tagged Pack-7 #114 Texture2D");

    /* Verify dev_Reset preserves source LUT tag */
    wp_a1_reset_dev(cpu, dev_obj);
    CHECK(dw8_d3d9_get_glyph_tagged_count() == 1u &&
          dw8_d3d9_test_glyph_tag_get(t2d) == 114,
          "WP-A1 G4d: dev_Reset preserves LUT tag for surviving managed Texture2D");

    /* Zero out t2d and re-unlock: must clear tag, bump g_sc.epoch, return original tex2d */
    uint64_t ep2 = dw8_d3d9_get_state_cache_epoch();
    wp_a1_fill_and_unlock_tex2d(cpu, t2d, 32u, 32u, 0x00u);
    uint64_t ep3 = dw8_d3d9_get_state_cache_epoch();
    wp_a1_set_tex(cpu, dev_obj, 0u, t2d);
    uint32_t orig_got = wp_a1_get_tex(cpu, dev_obj, 0u);
    wp_a1_release(cpu, orig_got);
    CHECK(dw8_d3d9_get_glyph_tagged_count() == 0u &&
          dw8_d3d9_test_glyph_tag_get(t2d) == -1 &&
          ep3 > ep2 &&
          orig_got == t2d,
          "WP-A1 G4e: Re-unlocking cleared tex2d scrubs tag, bumps g_sc.epoch, restores original tex2d");

    /* Group 5: Recycled COM slot reuse */
    wp_a1_fill_and_unlock_tex2d(cpu, t2d, 32u, 32u, 0xA0u);
    CHECK(dw8_d3d9_get_glyph_tagged_count() == 1u, "WP-A1 G5a: tagged tex2d prior to release");
    uint32_t old_t2d_va = t2d;
    wp_a1_set_tex(cpu, dev_obj, 0u, 0u);
    wp_a1_release(cpu, t2d);
    CHECK(dw8_d3d9_get_glyph_tagged_count() == 0u &&
          dw8_d3d9_test_glyph_tag_get(old_t2d_va) == -1,
          "WP-A1 G5b: releasing tagged tex2d scrubs LUT tag immediately");
    uint32_t reused = wp_a1_create_voltex(cpu, dev_obj, 8u, 8u, 128u, 21u);
    wp_a1_set_tex(cpu, dev_obj, 0u, reused);
    uint32_t reused_got = wp_a1_get_tex(cpu, dev_obj, 0u);
    wp_a1_release(cpu, reused_got);
    CHECK(reused == old_t2d_va &&
          dw8_d3d9_test_glyph_tag_get(reused) == -1 &&
          dw8_d3d9_get_glyph_tagged_count() == 0u &&
          wp_a1_vol_get_depth(cpu, reused, 0u) == 128u &&
          reused_got == reused,
          "WP-A1 G5c: recycled COM slot reused as VolumeTexture(128) has no stale glyph tag");

    dw8_d3d9_test_set_glyph_id_cb(NULL);
    g_wp_a1_target_hash = 0ull;

    /* Group 6a: 1,000,000 untagged A8R8G8B8 2D dev_SetTexture calls microbenchmark */
    {
        const uint32_t N = 1000000u;
        const int ROUNDS = 5;
        uint32_t fn_set = rd32(rd32(dev_obj) + 65u * 4u);
        uint32_t bench_untagged = wp_a1_create_tex2d(cpu, dev_obj, 64u, 64u, 21u);
        uint32_t bench_tagged   = wp_a1_create_tex2d(cpu, dev_obj, 32u, 32u, 21u);
        uint64_t t_base[5], t_act[5];

        /* Warm up state cache on stage 0 with bench_untagged */
        wp_a1_set_tex(cpu, dev_obj, 0u, bench_untagged);
        for (uint32_t i = 0u; i < 10000u; ++i) {
            push32(cpu, bench_untagged); push32(cpu, 0u); push32(cpu, dev_obj);
            push32(cpu, 0x00401530u); dispatch(cpu, fn_set);
        }

        for (int r = 0; r < ROUNDS; ++r) {
            /* Baseline: g_glyph_tagged_count == 0 (L1 early exit / zero-lookup baseline) */
            dw8_d3d9_test_glyph_tag_scrub(bench_tagged);
            uint64_t t0 = wp_a1_mono_ns();
            for (uint32_t i = 0u; i < N; ++i) {
                push32(cpu, bench_untagged); push32(cpu, 0u); push32(cpu, dev_obj);
                push32(cpu, 0x00401530u); dispatch(cpu, fn_set);
            }
            uint64_t t1 = wp_a1_mono_ns();
            t_base[r] = t1 - t0;

            /* Active: g_glyph_tagged_count == 1 (disables L1, forces L2+L3 lookup on every call) */
            dw8_d3d9_test_glyph_tag_set(bench_tagged, 114);
            uint64_t t2 = wp_a1_mono_ns();
            for (uint32_t i = 0u; i < N; ++i) {
                push32(cpu, bench_untagged); push32(cpu, 0u); push32(cpu, dev_obj);
                push32(cpu, 0x00401530u); dispatch(cpu, fn_set);
            }
            uint64_t t3 = wp_a1_mono_ns();
            t_act[r] = t3 - t2;
        }
        dw8_d3d9_test_glyph_tag_scrub(bench_tagged);
        wp_a1_set_tex(cpu, dev_obj, 0u, 0u);
        wp_a1_release(cpu, bench_tagged);
        wp_a1_release(cpu, bench_untagged);

        qsort(t_base, ROUNDS, sizeof(uint64_t), wp_a1_cmp_u64);
        qsort(t_act,  ROUNDS, sizeof(uint64_t), wp_a1_cmp_u64);
        double base_ns  = (double)t_base[ROUNDS / 2] / (double)N;
        double act_ns   = (double)t_act[ROUNDS / 2]  / (double)N;
        double delta_ns = act_ns - base_ns;
        double delta_pct = (base_ns > 0.0) ? (delta_ns / base_ns) * 100.0 : 0.0;
        printf("  [WP-A1 BENCH] 1M untagged A8R8G8B8 2D dev_SetTexture (5-round median): "
               "base=%.2f ns/call, active=%.2f ns/call, delta=%+.2f ns/call (%+.2f%%)\n",
               base_ns, act_ns, delta_ns, delta_pct);
        /* Note: Under ASan/TSan instrumentation builds, timing is instrumentation-bound;
         * still run all 1M calls for race/memory checking, and enforce hard timing gate in -O3. */
#if defined(__SANITIZE_THREAD__) || (defined(__has_feature) && __has_feature(thread_sanitizer))
        printf("  [WP-A1 BENCH] (TSan build detected; hard timing gate enforced in -O3 build)\n");
#elif defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
        printf("  [WP-A1 BENCH] (ASan build detected; hard timing gate enforced in -O3 build)\n");
#else
        if (getenv("DW8_QEMU_EMULATION") != NULL ||
            getenv("DW8_UNDER_QEMU") != NULL ||
            getenv("QEMU_LD_PREFIX") != NULL) {
            printf("  [WP-A1 BENCH] (QEMU TCG emulation detected; 1M functional calls verified, bare-metal ns timing gate enforced on native -O3)\n");
        } else {
            CHECK(delta_pct < 5.0 || delta_ns < 3.0,
                  "WP-A1 G6a: dev_SetTexture L2/L3 overhead < 5% or < 3 ns/call");
        }
#endif
    }

    /* Group 6b: 65-collision g_glyph_overflow tombstone test (T0..T64) */
    {
        dw8_d3d9_test_glyph_tag_clear_all();
        uint32_t target_slot = dw8_d3d9_test_glyph_ovf_slot(DW8_HEAP_BASE);
        uint32_t coll[65];
        uint32_t found = 0u;
        for (uint32_t va = DW8_HEAP_BASE; va < DW8_HEAP_END && found < 65u; va += 16u) {
            if (dw8_d3d9_test_glyph_ovf_slot(va) == target_slot) {
                coll[found++] = va;
            }
        }
        CHECK(found == 65u, "WP-A1 G6b-0: constructed 65 colliding overflow VAs >= DW8_COM_ARENA_END");

        /* (1) Insert T0, T1, T2; scrub T1 -> tombstone; T2 still hits */
        dw8_d3d9_test_glyph_tag_set(coll[0], 114);
        dw8_d3d9_test_glyph_tag_set(coll[1], 115);
        dw8_d3d9_test_glyph_tag_set(coll[2], 116);
        CHECK(dw8_d3d9_get_glyph_overflow_count() == 3u &&
              dw8_d3d9_get_glyph_tagged_count() == 3u &&
              dw8_d3d9_test_glyph_tag_get(coll[2]) == 116,
              "WP-A1 G6b-1a: inserted T0..T2 into overflow probe chain");

        dw8_d3d9_test_glyph_tag_scrub(coll[1]);
        uint32_t slot1 = (target_slot + 1u) & 1023u;
        CHECK(dw8_d3d9_test_glyph_ovf_raw_va(slot1) == 0xFFFFFFFFu &&
              dw8_d3d9_get_glyph_overflow_count() == 2u &&
              dw8_d3d9_get_glyph_tagged_count() == 2u &&
              dw8_d3d9_test_glyph_tag_get(coll[1]) == -1 &&
              dw8_d3d9_test_glyph_tag_get(coll[2]) == 116,
              "WP-A1 G6b-1b: scrub(T1) writes TOMBSTONE without breaking T2 lookup");

        /* (2) Insert T3 -> reuses tombstone slot1 */
        dw8_d3d9_test_glyph_tag_set(coll[3], 117);
        CHECK(dw8_d3d9_test_glyph_ovf_raw_va(slot1) == coll[3] &&
              dw8_d3d9_test_glyph_tag_get(coll[3]) == 117 &&
              dw8_d3d9_get_glyph_overflow_count() == 3u &&
              dw8_d3d9_get_glyph_tagged_count() == 3u,
              "WP-A1 G6b-2: insert(T3) reuses TOMBSTONE slot and preserves exact counts");

        /* (3) Fill remaining 61 slots (total 64 live entries filling probe window 0..63),
         * then insert 65th colliding VA (coll[1] recycled as 65th unique VA) -> warns once & returns -1 */
        for (uint32_t i = 4u; i < 65u; ++i) {
            int32_t spr = 114 + (int32_t)(i % 47u);
            dw8_d3d9_test_glyph_tag_set(coll[i], spr);
        }
        CHECK(dw8_d3d9_get_glyph_overflow_count() == 64u &&
              dw8_d3d9_get_glyph_tagged_count() == 64u &&
              dw8_d3d9_test_glyph_ovf_warned() == 0,
              "WP-A1 G6b-3a: filled all 64 overflow probe slots without warning");

        dw8_d3d9_test_glyph_tag_set(coll[1], 120); /* 65th distinct VA in full 64-probe window */
        CHECK(dw8_d3d9_test_glyph_ovf_warned() == 1 &&
              dw8_d3d9_test_glyph_tag_get(coll[1]) == -1 &&
              dw8_d3d9_get_glyph_overflow_count() == 64u &&
              dw8_d3d9_get_glyph_tagged_count() == 64u,
              "WP-A1 G6b-3b: 65th collision warns once, leaves untagged (-1), no full-table scan");

        /* (4) Scrub all 64 live entries -> counts return strictly to 0 */
        dw8_d3d9_test_glyph_tag_scrub(coll[0]);
        dw8_d3d9_test_glyph_tag_scrub(coll[2]);
        dw8_d3d9_test_glyph_tag_scrub(coll[3]);
        for (uint32_t i = 4u; i < 65u; ++i) {
            dw8_d3d9_test_glyph_tag_scrub(coll[i]);
        }
        CHECK(dw8_d3d9_get_glyph_overflow_count() == 0u &&
              dw8_d3d9_get_glyph_tagged_count() == 0u,
              "WP-A1 G6b-4: scrubbing all 64 overflow entries returns both counts to 0");
    }

    wp_a1_release(cpu, t2d_dst);
    wp_a1_release(cpu, cube);
    wp_a1_release(cpu, vt64);
    wp_a1_release(cpu, reused);
    for (int i = 0; i < 3; ++i) wp_a1_release(cpu, vts[i]);
    dw8_ui_set_glyph_layout(saved_layout);
    CHECK(cpu->esp == esp0, "WP-A1 exact ESP balance restored");
    return 0;
}

int main(int argc, char **argv) {
    const char *exe_path = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe";
    const char *only_test = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
            only_test = argv[++i];
        } else {
            exe_path = argv[i];
        }
    }

    /* Default to 4-thread VCOMP pool for deterministic MT smoke testing unless overridden */
    setenv("DW8_VCOMP_THREADS", "4", 0);

    printf("=== dw8-recomp Runtime Smoke Test ===\n");

    /* 1. Initialize 4 GiB guest window */
    CHECK(dw8_mem_init() == 0 && g_dw8_mem_base != NULL, "4 GiB guest window mapped");
    dw8_win32_set_game_dir("/mnt/d/BaiduNetdiskDownload/wushuang7/DW8");

    /* 2. Initialize dispatcher & register all 12 DLL shims */
    CHECK(dw8_dispatch_init() == 0, "Dispatcher initialized");
    dw8_register_all_shims();

    /* 3. Load Launch.exe and verify PE headers, sections, and 201/201 imports */
    dw8_pe_info_t pe;
    CHECK(dw8_pe_load(exe_path, &pe) == 0, "Launch.exe loaded into guest memory");

    printf("  ImageBase=0x%08X  EntryPoint=0x%08X  Sections=%u (loaded=%u, skipped=%u)\n",
           pe.image_base, pe.entry_point_va, pe.section_count, pe.loaded_sections, pe.skipped_sections);
    printf("  DLLs=%u  Imports=%u/%u resolved  Unresolved=%u\n",
           pe.dll_count, pe.resolved_imports, pe.total_imports, pe.unresolved_imports);

    CHECK(pe.image_base == 0x00400000u, "ImageBase == 0x00400000");
    CHECK(pe.entry_point_va == 0x005B257Cu, "EntryPoint == 0x005B257C");
    CHECK(pe.skipped_sections == 1u, ".bind section skipped");
    CHECK(pe.dll_count == 12u, "All 12 imported DLLs processed");
    CHECK(pe.total_imports == 201u, "Total imports == 201");
    CHECK(pe.resolved_imports == 201u && pe.unresolved_imports == 0u,
          "ALL 201/201 imports resolved with 0 unresolved");

    /* 4. Allocate main thread stack & TIB */
    uint32_t stack_bottom = 0;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = dw8_tib_alloc(1000u, stack_top, stack_bottom);
    CHECK(stack_top == 0x0FFFF000u, "Main stack top == 0x0FFFF000");
    CHECK(tib_va == 0x00010000u && rd32(tib_va + 0x18u) == tib_va && rd32(tib_va) == 0xFFFFFFFFu,
          "Main thread TIB initialized (FS:[0]=0xFFFFFFFF, FS:[0x18]=self)");

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top;
    cpu.fs_base = tib_va;

    /* 5. Test guest heap allocator */
    uint32_t p1 = dw8_heap_alloc(128, 1);
    CHECK(p1 >= DW8_HEAP_BASE && dw8_heap_size(p1) == 128u, "Guest heap alloc & size");
    wr32(p1, 0xCAFEBABEu);
    uint32_t p2 = dw8_heap_realloc(p1, 512, 1);
    CHECK(p2 >= DW8_HEAP_BASE && dw8_heap_size(p2) == 512u && rd32(p2) == 0xCAFEBABEu,
          "Guest heap realloc preserves data & updates size");
    CHECK(dw8_heap_free(p2) == 1, "Guest heap free");

    /* 6. Test IAT dispatch: Direct3DCreate9 -> IDirect3D9::CreateDevice -> IDirect3DDevice9::Present */
    uint32_t esp0 = cpu.esp;
    uint32_t iat_d3dcreate = rd32(0x009D32E4u); /* Direct3DCreate9 IAT slot */
    push32(&cpu, 32u); /* D3D_SDK_VERSION */
    push32(&cpu, 0x00401234u);
    dispatch(&cpu, iat_d3dcreate);
    uint32_t d3d9_obj = cpu.eax;
    CHECK(d3d9_obj >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
          "Direct3DCreate9 returned valid guest IDirect3D9 COM object with exact ESP balance");

    uint32_t dev_out_va = dw8_heap_alloc(4, 1);
    uint32_t d3d9_vtbl = rd32(d3d9_obj);
    uint32_t fn_create_dev = rd32(d3d9_vtbl + 16u * 4u); /* IDirect3D9::CreateDevice */
    push32(&cpu, dev_out_va);
    push32(&cpu, 0u);
    push32(&cpu, 0x40u);
    push32(&cpu, 0x00200010u);
    push32(&cpu, 1u);
    push32(&cpu, 0u);
    push32(&cpu, d3d9_obj);
    push32(&cpu, 0x00401238u);
    dispatch(&cpu, fn_create_dev);
    uint32_t dev_obj = rd32(dev_out_va);
    CHECK(cpu.eax == DW8_S_OK && dev_obj >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
          "IDirect3D9::CreateDevice returned IDirect3DDevice9 with exact ESP balance");

    /* Call IDirect3DDevice9::Present (slot 17, 5 args) */
    uint32_t fn_present = rd32(rd32(dev_obj) + 17u * 4u);
    push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 0u);
    push32(&cpu, dev_obj);
    push32(&cpu, 0x0040123Cu);
    dispatch(&cpu, fn_present);
    CHECK(cpu.eax == DW8_S_OK && cpu.esp == esp0,
          "IDirect3DDevice9::Present succeeded with exact ESP balance");

    /* 6b. WP-A1 D3D9 +0x1C header collision & 4-tier lock-free glyph LUT verification */
    if (test_d3d9_com_header_no_glyph_collision(&cpu, dev_obj) != 0) {
        return 1;
    }
    if (only_test && strcmp(only_test, "d3d9_com_header_no_glyph_collision") == 0) {
        dw8_d3d9_shutdown();
        dw8_dispatch_shutdown();
        dw8_mem_shutdown();
        printf("=== TEST %s PASSED ===\n", only_test);
        return 0;
    }

    /* 7. Test d3dx9_43.dll!D3DXMatrixMultiply wired to d3dx9_math.cpp */
    uint32_t m_a = dw8_heap_alloc(64, 1);
    uint32_t m_b = dw8_heap_alloc(64, 1);
    uint32_t m_o = dw8_heap_alloc(64, 1);
    for (int i = 0; i < 4; ++i) {
        wrf32(m_a + (uint32_t)((i * 4 + i) * 4), 2.0);
        wrf32(m_b + (uint32_t)((i * 4 + i) * 4), 3.0);
    }
    uint32_t iat_matmul = rd32(0x009D32FCu); /* D3DXMatrixMultiply IAT slot */
    push32(&cpu, m_b); push32(&cpu, m_a); push32(&cpu, m_o);
    push32(&cpu, 0x00401240u);
    dispatch(&cpu, iat_matmul);
    CHECK(cpu.eax == m_o && fabsf(rdss(m_o) - 6.0f) < 1e-5f && cpu.esp == esp0,
          "d3dx9_43!D3DXMatrixMultiply computed 2*I * 3*I = 6*I via d3dx9_math.cpp");

    /* 8. Test VCOMP100!_vcomp_fork (__cdecl) invoking stub microtask */
    uint32_t iat_vcomp_fork = rd32(0x009D32B8u);
    push32(&cpu, 25u);           /* arg1 */
    push32(&cpu, 17u);           /* arg0 */
    push32(&cpu, 0x00401000u);   /* microtask VA */
    push32(&cpu, 2u);            /* nargs = 2 */
    push32(&cpu, 1u);            /* ifval = 1 */
    push32(&cpu, 0x00401244u);
    dispatch(&cpu, iat_vcomp_fork);
    cpu.esp += 20u;              /* __cdecl caller cleans 5 args */
    CHECK(g_microtask_sum == 42u && cpu.esp == esp0,
          "VCOMP100!_vcomp_fork synchronously executed microtask(17, 25) == 42");

    /* 9. Test ole32!CoCreateInstance for XAudio2 & DirectShow */
    uint32_t guid_va = dw8_heap_alloc(32, 1);
    uint32_t ppv_va  = dw8_heap_alloc(4, 1);
    /* CLSID_XAudio2 = 5a508685-a254-4fba-9b82-9a24b00306af */
    wr32(guid_va + 0, 0x5a508685u); wr16(guid_va + 4, 0xa254u); wr16(guid_va + 6, 0x4fbau);
    uint8_t d4[8] = {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf};
    memcpy(DW8_PTR(guid_va + 8), d4, 8);
    uint32_t iat_cocreate = rd32(0x009D3320u); /* CoCreateInstance */
    push32(&cpu, ppv_va); push32(&cpu, guid_va); push32(&cpu, 1u); push32(&cpu, 0u); push32(&cpu, guid_va);
    push32(&cpu, 0x00401248u);
    dispatch(&cpu, iat_cocreate);
    CHECK(cpu.eax == DW8_S_OK && rd32(ppv_va) >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
          "ole32!CoCreateInstance(CLSID_XAudio2) returned synthetic IXAudio2");

    /* 10. Test DINPUT8!DirectInput8Create */
    uint32_t iat_di8 = rd32(0x009D3014u);
    wr32(ppv_va, 0);
    push32(&cpu, 0u); push32(&cpu, ppv_va); push32(&cpu, guid_va); push32(&cpu, 0x0800u); push32(&cpu, 0x00400000u);
    push32(&cpu, 0x0040124Cu);
    dispatch(&cpu, iat_di8);
    CHECK(cpu.eax == DW8_S_OK && rd32(ppv_va) >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
          "DINPUT8!DirectInput8Create returned synthetic IDirectInput8A");

    /* 11. Test DX9 CTAB parser via D3DXGetShaderConstantTable */
    {
        /* Synthesize a valid vs_3_0 shader with a CTAB comment containing g_mWVP (c0..c3) */
        uint32_t bc = dw8_heap_alloc(256u, 1);
        uint32_t ctab_off = 12u; /* bytes from bc: [0]=ver, [4]=COMMENT, [8]='CTAB', [12]=D3DXSHADER_CONSTANTTABLE */
        uint32_t ctab_sz  = 128u;
        wr32(bc + 0u, 0xFFFE0300u); /* vs_3_0 */
        wr32(bc + 4u, 0x0000FFFEu | (((ctab_sz / 4u) + 1u) << 16)); /* D3DSIO_COMMENT */
        wr32(bc + 8u, 0x42415443u); /* 'CTAB' */
        /* D3DXSHADER_CONSTANTTABLE at bc + ctab_off */
        wr32(bc + ctab_off + 0u,  28u);         /* Size */
        wr32(bc + ctab_off + 4u,  96u);         /* Creator offset */
        wr32(bc + ctab_off + 8u,  0xFFFE0300u); /* Version */
        wr32(bc + ctab_off + 12u, 1u);          /* Constants = 1 */
        wr32(bc + ctab_off + 16u, 28u);         /* ConstantInfo offset */
        wr32(bc + ctab_off + 20u, 0u);          /* Flags */
        wr32(bc + ctab_off + 24u, 112u);        /* Target offset */
        /* D3DXSHADER_CONSTANTINFO[0] at offset 28 */
        wr32(bc + ctab_off + 28u + 0u,  80u);   /* Name offset */
        wr16(bc + ctab_off + 28u + 4u,  2u);    /* D3DXRS_FLOAT4 */
        wr16(bc + ctab_off + 28u + 6u,  4u);    /* RegisterIndex = c4 */
        wr16(bc + ctab_off + 28u + 8u,  4u);    /* RegisterCount = 4 */
        wr32(bc + ctab_off + 28u + 12u, 48u);   /* TypeInfo offset */
        wr32(bc + ctab_off + 28u + 16u, 0u);    /* DefaultValue */
        /* D3DXSHADER_TYPEINFO at offset 48 */
        wr16(bc + ctab_off + 48u + 0u, 3u);     /* D3DXPC_MATRIX_COLUMNS */
        wr16(bc + ctab_off + 48u + 2u, 3u);     /* D3DXPT_FLOAT */
        wr16(bc + ctab_off + 48u + 4u, 4u);     /* Rows */
        wr16(bc + ctab_off + 48u + 6u, 4u);     /* Columns */
        wr16(bc + ctab_off + 48u + 8u, 1u);     /* Elements */
        wr16(bc + ctab_off + 48u + 10u, 0u);    /* StructMembers */
        wr32(bc + ctab_off + 48u + 12u, 0u);    /* StructMemberInfo */
        /* Strings */
        memcpy(DW8_PTR(bc + ctab_off + 80u),  "g_mWVP", 7);
        memcpy(DW8_PTR(bc + ctab_off + 96u),  "fxc_test", 9);
        memcpy(DW8_PTR(bc + ctab_off + 112u), "vs_3_0", 7);
        wr32(bc + ctab_off + ctab_sz, 0x0000FFFFu); /* D3DSIO_END */

        uint32_t ct_out = dw8_heap_alloc(4u, 1);
        uint32_t iat_ctab = rd32(0x009D32F8u); /* D3DXGetShaderConstantTable */
        push32(&cpu, ct_out); push32(&cpu, bc);
        push32(&cpu, 0x00401250u);
        dispatch(&cpu, iat_ctab);
        uint32_t ct_obj = rd32(ct_out);
        CHECK(cpu.eax == DW8_S_OK && ct_obj >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
              "D3DXGetShaderConstantTable parsed synthetic VS 3.0 CTAB");

        uint32_t ct_vtbl = rd32(ct_obj);
        /* GetDesc (slot 5, 2 args) */
        uint32_t desc_va = dw8_heap_alloc(12u, 1);
        push32(&cpu, desc_va); push32(&cpu, ct_obj);
        push32(&cpu, 0x00401254u);
        dispatch(&cpu, rd32(ct_vtbl + 5u * 4u));
        CHECK(cpu.eax == DW8_S_OK && rd32(desc_va + 4u) == 0xFFFE0300u && rd32(desc_va + 8u) == 1u && cpu.esp == esp0,
              "ID3DXConstantTable::GetDesc returned ver=vs_3_0, Constants=1");

        /* GetConstantByName (slot 9, 3 args) */
        uint32_t name_va = dw8_guest_strdup("g_mWVP");
        push32(&cpu, name_va); push32(&cpu, 0u); push32(&cpu, ct_obj);
        push32(&cpu, 0x00401258u);
        dispatch(&cpu, rd32(ct_vtbl + 9u * 4u));
        uint32_t h_wvp = cpu.eax;
        CHECK(h_wvp != 0u && cpu.esp == esp0,
              "ID3DXConstantTable::GetConstantByName(\"g_mWVP\") returned valid D3DXHANDLE");

        /* GetConstantDesc (slot 6, 4 args) */
        uint32_t cdesc_va = dw8_heap_alloc(48u, 1);
        uint32_t cnt_va   = dw8_heap_alloc(4u, 1);
        wr32(cnt_va, 1u);
        push32(&cpu, cnt_va); push32(&cpu, cdesc_va); push32(&cpu, h_wvp); push32(&cpu, ct_obj);
        push32(&cpu, 0x0040125Cu);
        dispatch(&cpu, rd32(ct_vtbl + 6u * 4u));
        CHECK(cpu.eax == DW8_S_OK && rd32(cdesc_va + 8u) == 4u && rd32(cdesc_va + 12u) == 4u && cpu.esp == esp0,
              "ID3DXConstantTable::GetConstantDesc reported c4..c7 (4x4 matrix)");

        /* SetMatrix (slot 21, 4 args) + verify via IDirect3DDevice9::GetVertexShaderConstantF (slot 95) */
        push32(&cpu, m_o); push32(&cpu, h_wvp); push32(&cpu, dev_obj); push32(&cpu, ct_obj);
        push32(&cpu, 0x00401260u);
        dispatch(&cpu, rd32(ct_vtbl + 21u * 4u));
        uint32_t readback = dw8_heap_alloc(64u, 1);
        push32(&cpu, 4u); push32(&cpu, readback); push32(&cpu, 4u); push32(&cpu, dev_obj);
        push32(&cpu, 0x00401264u);
        dispatch(&cpu, rd32(rd32(dev_obj) + 95u * 4u));
        CHECK(cpu.eax == DW8_S_OK && fabsf(rdss(readback) - 6.0f) < 1e-5f && cpu.esp == esp0,
              "ID3DXConstantTable::SetMatrix bound matrix into device VS constant c4..c7");
    }

    /* 12. Test Mode-B Multi-Threaded VCOMP100 Thread Pool (T = 4: static, dynamic chunk=1, barrier) */
    {
        uint32_t iat_get_procs = rd32(0x009D32A8u); /* omp_get_num_procs */
        uint32_t iat_omp_set   = rd32(0x009D32A4u); /* omp_set_num_threads */
        uint32_t iat_vc_set    = rd32(0x009D32C4u); /* _vcomp_set_num_threads */

        push32(&cpu, 0x00401270u);
        dispatch(&cpu, iat_get_procs);
        uint32_t pool_procs = cpu.eax;
        CHECK(pool_procs >= 4u && cpu.esp == esp0,
              "VCOMP100!omp_get_num_procs returned >= 4 worker threads");

        /* 12a. One-shot _vcomp_set_num_threads(4) + static cyclic partitioning (64 iters) */
        const uint32_t kStaticN = 64u;
        uint32_t static_counts = dw8_heap_alloc(kStaticN * 4u, 1);
        g_mt_static_participants = 0u;
        memset(g_mt_static_tibs, 0, sizeof(g_mt_static_tibs));

        push32(&cpu, 1u);
        push32(&cpu, 0x00401272u);
        dispatch(&cpu, iat_omp_set); /* persistent default = 1 */
        cpu.esp += 4u;

        push32(&cpu, 4u);
        push32(&cpu, 0x00401274u);
        dispatch(&cpu, iat_vc_set);  /* one-shot override = 4 */
        cpu.esp += 4u;

        push32(&cpu, kStaticN);          /* arg1: total_iters */
        push32(&cpu, static_counts);     /* arg0: counts_va */
        push32(&cpu, 0x00401010u);       /* microtask: stub_vcomp_mt_static */
        push32(&cpu, 2u);                /* nargs = 2 */
        push32(&cpu, 1u);                /* ifval = 1 */
        push32(&cpu, 0x00401278u);
        dispatch(&cpu, iat_vcomp_fork);
        cpu.esp += 20u;

        int static_ok = 1;
        for (uint32_t i = 0; i < kStaticN; ++i) {
            if (rd32(static_counts + i * 4u) != 1u) { static_ok = 0; break; }
        }
        int unique_tibs = 0;
        for (uint32_t i = 0; i < g_mt_static_participants && i < 8u; ++i) {
            if (g_mt_static_tibs[i] < DW8_TIB_BASE || g_mt_static_tibs[i] >= DW8_TIB_END) continue;
            int dup = 0;
            for (uint32_t j = 0; j < i; ++j) {
                if (g_mt_static_tibs[j] == g_mt_static_tibs[i]) { dup = 1; break; }
            }
            if (!dup) unique_tibs++;
        }
        CHECK(static_ok && g_mt_static_participants == 4u && unique_tibs == 4 && cpu.esp == esp0,
              "VCOMP100 MT static(1) across 4 threads executed all 64 iters once with 4 unique TIBs & exact ESP");

        /* 12b. Persistent omp_set_num_threads(4) + dynamic(chunk=1) atomic queue + explicit _vcomp_barrier */
        const uint32_t kDynN = 128u;
        uint32_t dyn_counts = dw8_heap_alloc(kDynN * 4u, 1);
        uint32_t phase2_cnt = dw8_heap_alloc(4u, 1);
        g_mt_dyn_chunk_errors = 0u;
        g_mt_dyn_barrier_errors = 0u;

        push32(&cpu, 4u);
        push32(&cpu, 0x0040127Cu);
        dispatch(&cpu, iat_omp_set);
        cpu.esp += 4u;

        push32(&cpu, kDynN);             /* arg2: total_iters */
        push32(&cpu, phase2_cnt);        /* arg1: phase2_va */
        push32(&cpu, dyn_counts);        /* arg0: counts_va */
        push32(&cpu, 0x00401020u);       /* microtask: stub_vcomp_mt_dynamic */
        push32(&cpu, 3u);                /* nargs = 3 */
        push32(&cpu, 1u);                /* ifval = 1 */
        push32(&cpu, 0x00401280u);
        dispatch(&cpu, iat_vcomp_fork);
        cpu.esp += 24u;

        int dyn_ok = 1;
        for (uint32_t i = 0; i < kDynN; ++i) {
            if (rd32(dyn_counts + i * 4u) != 1u) { dyn_ok = 0; break; }
        }
        CHECK(dyn_ok && g_mt_dyn_chunk_errors == 0u && g_mt_dyn_barrier_errors == 0u &&
              rd32(phase2_cnt) == 4u && cpu.esp == esp0,
              "VCOMP100 MT dynamic(1) + _vcomp_barrier across 4 threads executed all 128 iters once with 0 races");

        /* 12c. ifval == 0 forces synchronous T == 1 execution even with omp_set_num_threads(4) */
        memset(DW8_PTR(dyn_counts), 0, kDynN * 4u);
        wr32(phase2_cnt, 0u);
        push32(&cpu, kDynN);
        push32(&cpu, phase2_cnt);
        push32(&cpu, dyn_counts);
        push32(&cpu, 0x00401020u);
        push32(&cpu, 3u);
        push32(&cpu, 0u);                /* ifval = 0 -> single thread */
        push32(&cpu, 0x00401284u);
        dispatch(&cpu, iat_vcomp_fork);
        cpu.esp += 24u;

        int dyn_if0_ok = 1;
        for (uint32_t i = 0; i < kDynN; ++i) {
            if (rd32(dyn_counts + i * 4u) != 1u) { dyn_if0_ok = 0; break; }
        }
        CHECK(dyn_if0_ok && rd32(phase2_cnt) == 1u && cpu.esp == esp0,
              "VCOMP100 _vcomp_fork(ifval=0) ran synchronously on T=1 with exact ESP balance");
    }

    /* 13. Test O(1) lock-free CRITICAL_SECTION fast path, lazy init, and Delete/Reinit ABA safety */
    {
        uint32_t cs_va = dw8_heap_alloc(24u, 1);
        uint32_t cs_lazy_va = dw8_heap_alloc(24u, 1);
        uint32_t iat_cs_init  = dw8_lookup_proc_address("KERNEL32.dll", "InitializeCriticalSection");
        uint32_t iat_cs_enter = dw8_lookup_proc_address("KERNEL32.dll", "EnterCriticalSection");
        uint32_t iat_cs_leave = dw8_lookup_proc_address("KERNEL32.dll", "LeaveCriticalSection");
        uint32_t iat_cs_del   = dw8_lookup_proc_address("KERNEL32.dll", "DeleteCriticalSection");

        push32(&cpu, cs_va); push32(&cpu, 0x00401290u); dispatch(&cpu, iat_cs_init);
        uint32_t tag1 = rd32(cs_va + 0x10u);
        CHECK((tag1 & 0xFF000000u) == 0xC5000000u && cpu.esp == esp0,
              "KERNEL32!InitializeCriticalSection embedded O(1) slot tag at CS+0x10");

        /* Recursive Enter x2 + Leave x2 */
        push32(&cpu, cs_va); push32(&cpu, 0x00401294u); dispatch(&cpu, iat_cs_enter);
        push32(&cpu, cs_va); push32(&cpu, 0x00401298u); dispatch(&cpu, iat_cs_enter);
        push32(&cpu, cs_va); push32(&cpu, 0x0040129Cu); dispatch(&cpu, iat_cs_leave);
        push32(&cpu, cs_va); push32(&cpu, 0x004012A0u); dispatch(&cpu, iat_cs_leave);

        /* Delete clears tag, Re-init bumps generation counter (ABA prevention) */
        push32(&cpu, cs_va); push32(&cpu, 0x004012A4u); dispatch(&cpu, iat_cs_del);
        CHECK(rd32(cs_va + 0x10u) == 0u, "KERNEL32!DeleteCriticalSection cleared CS+0x10 tag");
        push32(&cpu, cs_va); push32(&cpu, 0x004012A8u); dispatch(&cpu, iat_cs_init);
        uint32_t tag2 = rd32(cs_va + 0x10u);
        CHECK((tag2 & 0xFF000000u) == 0xC5000000u && tag2 != tag1,
              "KERNEL32!InitializeCriticalSection bumped generation counter on slot reuse");
        push32(&cpu, cs_va); push32(&cpu, 0x004012ACu); dispatch(&cpu, iat_cs_del);

        /* Lazy zero-initialized static CRITICAL_SECTION fallback */
        push32(&cpu, cs_lazy_va); push32(&cpu, 0x004012B0u); dispatch(&cpu, iat_cs_enter);
        CHECK((rd32(cs_lazy_va + 0x10u) & 0xFF000000u) == 0xC5000000u,
              "KERNEL32!EnterCriticalSection lazily bound zero-initialized CS to O(1) tag");
        push32(&cpu, cs_lazy_va); push32(&cpu, 0x004012B4u); dispatch(&cpu, iat_cs_leave);
        push32(&cpu, cs_lazy_va); push32(&cpu, 0x004012B8u); dispatch(&cpu, iat_cs_del);
        CHECK(cpu.esp == esp0, "CRITICAL_SECTION lifecycle preserved exact ESP balance");
    }

    /* 14. Test DirectXMath-backed d3dx9_43 math routines (Inverse, Singular, RotationAxis, Quat, LookAtRH, Plane) */
    {
        uint32_t fn_inv   = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXMatrixInverse");
        uint32_t fn_rot   = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXMatrixRotationAxis");
        uint32_t fn_look  = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXMatrixLookAtRH");
        uint32_t fn_quat  = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXQuaternionRotationMatrix");
        uint32_t fn_plane = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXPlaneFromPoints");

        uint32_t mat_va  = dw8_heap_alloc(64u, 1);
        uint32_t inv_va  = dw8_heap_alloc(64u, 1);
        uint32_t prod_va = dw8_heap_alloc(64u, 1);
        uint32_t det_va  = dw8_heap_alloc(4u, 1);
        uint32_t vec_va  = dw8_heap_alloc(64u, 1);
        uint32_t quat_va = dw8_heap_alloc(16u, 1);
        uint32_t pln_va  = dw8_heap_alloc(16u, 1);

        /* 90-degree rotation around Z axis: (0, 0, 2) -> normalized (0, 0, 1), angle = pi/2 */
        wrf32(vec_va + 0u, 0.0); wrf32(vec_va + 4u, 0.0); wrf32(vec_va + 8u, 2.0);
        float half_pi = 1.57079632679f;
        uint32_t half_pi_bits = 0;
        memcpy(&half_pi_bits, &half_pi, 4);
        push32(&cpu, half_pi_bits); push32(&cpu, vec_va); push32(&cpu, mat_va);
        push32(&cpu, 0x00401300u);
        dispatch(&cpu, fn_rot);
        /* Add translation (10, -20, 30) in row 3 so inverse tests full affine matrix */
        wrf32(mat_va + 48u, 10.0); wrf32(mat_va + 52u, -20.0); wrf32(mat_va + 56u, 30.0);

        push32(&cpu, mat_va); push32(&cpu, det_va); push32(&cpu, inv_va);
        push32(&cpu, 0x00401304u);
        dispatch(&cpu, fn_inv);
        CHECK(cpu.eax == inv_va && fabsf(rdss(det_va) - 1.0f) < 1e-4f && cpu.esp == esp0,
              "DirectXMath D3DXMatrixRotationAxis + D3DXMatrixInverse computed det=1.0");

        push32(&cpu, inv_va); push32(&cpu, mat_va); push32(&cpu, prod_va);
        push32(&cpu, 0x00401308u);
        dispatch(&cpu, iat_matmul);
        int ident_ok = (fabsf(rdss(prod_va + 0u) - 1.0f) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 20u) - 1.0f) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 40u) - 1.0f) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 60u) - 1.0f) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 48u)) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 52u)) < 1e-4f) &&
                       (fabsf(rdss(prod_va + 56u)) < 1e-4f);
        CHECK(ident_ok && cpu.esp == esp0, "DirectXMath M * M^-1 == I within 1e-4 tolerance");

        /* Singular matrix inverse must return 0 (NULL) and preserve destination buffer */
        uint32_t zero_mat = dw8_heap_alloc(64u, 1);
        wr32(inv_va, 0x12345678u);
        push32(&cpu, zero_mat); push32(&cpu, det_va); push32(&cpu, inv_va);
        push32(&cpu, 0x0040130Cu);
        dispatch(&cpu, fn_inv);
        CHECK(cpu.eax == 0u && rd32(inv_va) == 0x12345678u && cpu.esp == esp0,
              "DirectXMath D3DXMatrixInverse returned NULL on singular matrix without overwriting out");

        /* Quaternion from pure 90-deg Z rotation: q = (0, 0, sin(pi/4), cos(pi/4)) */
        wrf32(mat_va + 48u, 0.0); wrf32(mat_va + 52u, 0.0); wrf32(mat_va + 56u, 0.0);
        push32(&cpu, mat_va); push32(&cpu, quat_va);
        push32(&cpu, 0x00401310u);
        dispatch(&cpu, fn_quat);
        CHECK(cpu.eax == quat_va &&
              fabsf(rdss(quat_va + 8u) - 0.70710678f) < 1e-4f &&
              fabsf(rdss(quat_va + 12u) - 0.70710678f) < 1e-4f && cpu.esp == esp0,
              "DirectXMath D3DXQuaternionRotationMatrix extracted (0, 0, sqrt(2)/2, sqrt(2)/2)");

        /* LookAtRH: eye=(0,0,5), at=(0,0,0), up=(0,1,0) -> row3.z = -5 */
        wrf32(vec_va + 0u,  0.0); wrf32(vec_va + 4u,  0.0); wrf32(vec_va + 8u,  5.0);
        wrf32(vec_va + 12u, 0.0); wrf32(vec_va + 16u, 0.0); wrf32(vec_va + 20u, 0.0);
        wrf32(vec_va + 24u, 0.0); wrf32(vec_va + 28u, 1.0); wrf32(vec_va + 32u, 0.0);
        push32(&cpu, vec_va + 24u); push32(&cpu, vec_va + 12u); push32(&cpu, vec_va + 0u); push32(&cpu, mat_va);
        push32(&cpu, 0x00401314u);
        dispatch(&cpu, fn_look);
        CHECK(cpu.eax == mat_va && fabsf(rdss(mat_va + 56u) - (-5.0f)) < 1e-4f && cpu.esp == esp0,
              "DirectXMath D3DXMatrixLookAtRH computed right-handed view matrix (tz = -5)");

        /* PlaneFromPoints: (0,2,0), (1,2,0), (0,2,1) -> normal (0, -1, 0), d = 2  (or unit plane y=2) */
        wrf32(vec_va + 0u,  0.0); wrf32(vec_va + 4u,  2.0); wrf32(vec_va + 8u,  0.0);
        wrf32(vec_va + 12u, 0.0); wrf32(vec_va + 16u, 2.0); wrf32(vec_va + 20u, 1.0);
        wrf32(vec_va + 24u, 1.0); wrf32(vec_va + 28u, 2.0); wrf32(vec_va + 32u, 0.0);
        push32(&cpu, vec_va + 24u); push32(&cpu, vec_va + 12u); push32(&cpu, vec_va + 0u); push32(&cpu, pln_va);
        push32(&cpu, 0x00401318u);
        dispatch(&cpu, fn_plane);
        CHECK(cpu.eax == pln_va &&
              fabsf(rdss(pln_va + 4u) - 1.0f) < 1e-4f &&
              fabsf(rdss(pln_va + 12u) - (-2.0f)) < 1e-4f && cpu.esp == esp0,
              "DirectXMath D3DXPlaneFromPoints computed plane (0, 1, 0, -2)");
    }

    /* 15. Test CTAB SetMatrixArray & SetFloatArray single-batch upload + D3D9 state filter invariants */
    {
        /* Synthesize a vs_3_0 CTAB with g_Bones[2] (c10..c17, MATRIX_COLUMNS 4x4 x2) */
        uint32_t bc = dw8_heap_alloc(256u, 1);
        uint32_t ctab_off = 12u, ctab_sz = 128u;
        wr32(bc + 0u, 0xFFFE0300u);
        wr32(bc + 4u, 0x0000FFFEu | (((ctab_sz / 4u) + 1u) << 16));
        wr32(bc + 8u, 0x42415443u);
        wr32(bc + ctab_off + 0u,  28u);
        wr32(bc + ctab_off + 4u,  96u);
        wr32(bc + ctab_off + 8u,  0xFFFE0300u);
        wr32(bc + ctab_off + 12u, 1u);
        wr32(bc + ctab_off + 16u, 28u);
        wr32(bc + ctab_off + 24u, 112u);
        wr32(bc + ctab_off + 28u + 0u,  80u);
        wr16(bc + ctab_off + 28u + 4u,  2u);  /* FLOAT4 */
        wr16(bc + ctab_off + 28u + 6u,  10u); /* c10 */
        wr16(bc + ctab_off + 28u + 8u,  8u);  /* 8 regs = 2 matrices */
        wr32(bc + ctab_off + 28u + 12u, 48u);
        wr16(bc + ctab_off + 48u + 0u, 3u);   /* MATRIX_COLUMNS */
        wr16(bc + ctab_off + 48u + 2u, 3u);   /* FLOAT */
        wr16(bc + ctab_off + 48u + 4u, 4u);
        wr16(bc + ctab_off + 48u + 6u, 4u);
        wr16(bc + ctab_off + 48u + 8u, 2u);   /* Elements = 2 */
        memcpy(DW8_PTR(bc + ctab_off + 80u),  "g_Bones", 8);
        memcpy(DW8_PTR(bc + ctab_off + 96u),  "fxc_arr", 8);
        memcpy(DW8_PTR(bc + ctab_off + 112u), "vs_3_0",  7);
        wr32(bc + ctab_off + ctab_sz, 0x0000FFFFu);

        uint32_t ct_out = dw8_heap_alloc(4u, 1);
        push32(&cpu, ct_out); push32(&cpu, bc); push32(&cpu, 0x00401320u);
        dispatch(&cpu, rd32(0x009D32F8u));
        uint32_t ct_obj = rd32(ct_out);
        uint32_t ct_vtbl = rd32(ct_obj);
        uint32_t h_name = dw8_guest_strdup("g_Bones");
        push32(&cpu, h_name); push32(&cpu, 0u); push32(&cpu, ct_obj); push32(&cpu, 0x00401324u);
        dispatch(&cpu, rd32(ct_vtbl + 9u * 4u));
        uint32_t h_bones = cpu.eax;

        uint32_t mats_va = dw8_heap_alloc(128u, 1);
        /* Matrix 0 row3.x = 11.0 -> after transpose lands at c10.w (offset +12);
           Matrix 1 row3.y = 22.0 -> after transpose lands at c15.w (offset +64 + 16 + 12 = 92) */
        wrf32(mats_va + 48u, 11.0);
        wrf32(mats_va + 64u + 52u, 22.0);
        push32(&cpu, 2u); push32(&cpu, mats_va); push32(&cpu, h_bones); push32(&cpu, dev_obj); push32(&cpu, ct_obj);
        push32(&cpu, 0x00401328u);
        dispatch(&cpu, rd32(ct_vtbl + 22u * 4u)); /* SetMatrixArray */

        uint32_t rb = dw8_heap_alloc(128u, 1);
        push32(&cpu, 8u); push32(&cpu, rb); push32(&cpu, 10u); push32(&cpu, dev_obj);
        push32(&cpu, 0x0040132Cu);
        dispatch(&cpu, rd32(rd32(dev_obj) + 95u * 4u));
        CHECK(fabsf(rdss(rb + 12u) - 11.0f) < 1e-5f && fabsf(rdss(rb + 92u) - 22.0f) < 1e-5f && cpu.esp == esp0,
              "ID3DXConstantTable::SetMatrixArray transposed & batched 2 matrices into c10..c17");

        /* Test SetFloatArray with non-multiple-of-4 tail zero-padding (5 floats -> 2 regs c10..c11) */
        uint32_t fa_va = dw8_heap_alloc(20u, 1);
        for (uint32_t k = 0; k < 5u; ++k) wrf32(fa_va + k * 4u, (double)(k + 1u));
        push32(&cpu, 5u); push32(&cpu, fa_va); push32(&cpu, h_bones); push32(&cpu, dev_obj); push32(&cpu, ct_obj);
        push32(&cpu, 0x00401330u);
        dispatch(&cpu, rd32(ct_vtbl + 18u * 4u)); /* SetFloatArray */
        memset(DW8_PTR(rb), 0xFF, 32u);
        push32(&cpu, 2u); push32(&cpu, rb); push32(&cpu, 10u); push32(&cpu, dev_obj);
        push32(&cpu, 0x00401334u);
        dispatch(&cpu, rd32(rd32(dev_obj) + 95u * 4u));
        CHECK(fabsf(rdss(rb + 16u) - 5.0f) < 1e-5f && fabsf(rdss(rb + 20u)) < 1e-5f && cpu.esp == esp0,
              "ID3DXConstantTable::SetFloatArray batched 5 floats with zero-padded tail register");

        /* Test D3D9 redundant state filter + SetVertexDeclaration<->SetFVF + DrawPrimitiveUP + StateBlock bypass */
        uint32_t dev_vtbl = rd32(dev_obj);
        uint64_t c0 = 0, h0 = 0, c1 = 0, h1 = 0;
        dw8_d3d9_get_state_filter_stats(&c0, &h0);

        /* SetRenderState(7=ZENABLE, 1) twice -> +2 calls, +1 hit */
        push32(&cpu, 1u); push32(&cpu, 7u); push32(&cpu, dev_obj); push32(&cpu, 0x00401338u);
        dispatch(&cpu, rd32(dev_vtbl + 57u * 4u));
        push32(&cpu, 1u); push32(&cpu, 7u); push32(&cpu, dev_obj); push32(&cpu, 0x0040133Cu);
        dispatch(&cpu, rd32(dev_vtbl + 57u * 4u));
        dw8_d3d9_get_state_filter_stats(&c1, &h1);
        CHECK((c1 - c0) == 2u && (h1 - h0) == 1u && cpu.esp == esp0,
              "D3D9 state filter skipped redundant SetRenderState call");

        /* SetVertexDeclaration(0x100) -> SetFVF(0x144) -> SetVertexDeclaration(0x100) MUST NOT hit! */
        c0 = c1; h0 = h1;
        push32(&cpu, 0x100u); push32(&cpu, dev_obj); push32(&cpu, 0x00401340u);
        dispatch(&cpu, rd32(dev_vtbl + 87u * 4u));
        push32(&cpu, 0x144u); push32(&cpu, dev_obj); push32(&cpu, 0x00401344u);
        dispatch(&cpu, rd32(dev_vtbl + 89u * 4u));
        push32(&cpu, 0x100u); push32(&cpu, dev_obj); push32(&cpu, 0x00401348u);
        dispatch(&cpu, rd32(dev_vtbl + 87u * 4u));
        dw8_d3d9_get_state_filter_stats(&c1, &h1);
        CHECK((c1 - c0) == 3u && (h1 - h0) == 0u && cpu.esp == esp0,
              "D3D9 state filter cross-invalidated VertexDeclaration on SetFVF");

        /* SetStreamSource(0, vb, 0, 32) -> DrawPrimitiveUP -> SetStreamSource(0, vb, 0, 32) MUST NOT hit! */
        c0 = c1; h0 = h1;
        push32(&cpu, 32u); push32(&cpu, 0u); push32(&cpu, 0x200u); push32(&cpu, 0u); push32(&cpu, dev_obj);
        push32(&cpu, 0x0040134Cu);
        dispatch(&cpu, rd32(dev_vtbl + 100u * 4u));
        push32(&cpu, 32u); push32(&cpu, mats_va); push32(&cpu, 1u); push32(&cpu, 4u); push32(&cpu, dev_obj);
        push32(&cpu, 0x00401350u);
        dispatch(&cpu, rd32(dev_vtbl + 83u * 4u)); /* DrawPrimitiveUP */
        push32(&cpu, 32u); push32(&cpu, 0u); push32(&cpu, 0x200u); push32(&cpu, 0u); push32(&cpu, dev_obj);
        push32(&cpu, 0x00401354u);
        dispatch(&cpu, rd32(dev_vtbl + 100u * 4u));
        dw8_d3d9_get_state_filter_stats(&c1, &h1);
        CHECK((c1 - c0) == 2u && (h1 - h0) == 0u && cpu.esp == esp0,
              "D3D9 state filter invalidated StreamSource[0] after DrawPrimitiveUP");

        /* BeginStateBlock..EndStateBlock bypasses cache; StateBlock::Apply invalidates cache */
        c0 = c1; h0 = h1;
        uint32_t sb_out = dw8_heap_alloc(4u, 1);
        push32(&cpu, dev_obj); push32(&cpu, 0x00401358u);
        dispatch(&cpu, rd32(dev_vtbl + 60u * 4u)); /* BeginStateBlock */
        push32(&cpu, 1u); push32(&cpu, 7u); push32(&cpu, dev_obj); push32(&cpu, 0x0040135Cu);
        dispatch(&cpu, rd32(dev_vtbl + 57u * 4u)); /* bypassed during recording */
        push32(&cpu, sb_out); push32(&cpu, dev_obj); push32(&cpu, 0x00401360u);
        dispatch(&cpu, rd32(dev_vtbl + 61u * 4u)); /* EndStateBlock */
        uint32_t sb_obj = rd32(sb_out);
        push32(&cpu, sb_obj); push32(&cpu, 0x00401364u);
        dispatch(&cpu, rd32(rd32(sb_obj) + 5u * 4u)); /* StateBlock::Apply */
        push32(&cpu, 1u); push32(&cpu, 7u); push32(&cpu, dev_obj); push32(&cpu, 0x00401368u);
        dispatch(&cpu, rd32(dev_vtbl + 57u * 4u)); /* cache invalidated by Apply -> must miss! */
        dw8_d3d9_get_state_filter_stats(&c1, &h1);
        CHECK((c1 - c0) == 1u && (h1 - h0) == 0u && cpu.esp == esp0,
              "D3D9 state filter bypassed StateBlock recording and invalidated on StateBlock::Apply");
    }

    /* 16. Test Batch 3 CPU::xmm 16-byte alignment, SIMD NaN minps/maxps, and rep_movs/rep_stos overlap & LZ77 rules */
    {
        CHECK(((uintptr_t)&cpu.xmm[0] & 15u) == 0u, "CPU::xmm[0..7] is 16-byte aligned");

        XMM xa, xb, xr;
        uint32_t qnan_bits = 0x7FC00001u;
        float qnan = 0.0f;
        memcpy(&qnan, &qnan_bits, 4);
        xa.f32[0] = 1.0f;  xb.f32[0] = 3.0f;
        xa.f32[1] = 5.0f;  xb.f32[1] = 2.0f;
        xa.f32[2] = qnan;  xb.f32[2] = 4.0f;  /* NaN in dst -> must pick src (4.0f) */
        xa.f32[3] = 4.0f;  xb.f32[3] = qnan;  /* NaN in src -> must pick src (NaN) */
        xr = sse_vec_minps(xa, xb);
        CHECK(xr.f32[0] == 1.0f && xr.f32[1] == 2.0f && xr.f32[2] == 4.0f && (xr.f32[3] != xr.f32[3]),
              "sse_vec_minps matches exact x86 MINPS NaN 2nd-operand semantics");
        xr = sse_vec_maxps(xa, xb);
        CHECK(xr.f32[0] == 3.0f && xr.f32[1] == 5.0f && xr.f32[2] == 4.0f && (xr.f32[3] != xr.f32[3]),
              "sse_vec_maxps matches exact x86 MAXPS NaN 2nd-operand semantics");

        xa.f32[0] = 1.0f; xa.f32[1] = 2.0f; xa.f32[2] = 3.0f; xa.f32[3] = 4.0f;
        xb.f32[0] = 5.0f; xb.f32[1] = 6.0f; xb.f32[2] = 7.0f; xb.f32[3] = 8.0f;
        xr = xa;
        sse_haddps(&xr, xb);
        CHECK(xr.f32[0] == 3.0f && xr.f32[1] == 7.0f && xr.f32[2] == 11.0f && xr.f32[3] == 15.0f,
              "sse_haddps computed horizontal pairwise sums across dst and src");

        xr = xa;
        DW8_SHUFFLE_PS(xr, xb, 3, 0, 2, 1);
        CHECK(xr.f32[0] == 4.0f && xr.f32[1] == 1.0f && xr.f32[2] == 7.0f && xr.f32[3] == 6.0f,
              "DW8_SHUFFLE_PS selected exact lanes from dst and src");

        uint32_t sbuf = dw8_heap_alloc(128u, 1);
        /* rep_stosd non-uniform 32-bit pattern 0x12345678 */
        cpu.df = 0u;
        cpu.edi = sbuf;
        cpu.eax = 0x12345678u;
        cpu.ecx = 8u;
        rep_stos(&cpu, 4u);
        CHECK(cpu.ecx == 0u && cpu.edi == sbuf + 32u &&
              rd32(sbuf + 0u) == 0x12345678u && rd32(sbuf + 28u) == 0x12345678u,
              "rep_stos(4) filled non-uniform 32-bit pattern and advanced EDI");

        /* rep_movsb LZ77/RLE forward overlap (esi < edi < esi + ecx): replicate 'Z' */
        wr8(sbuf + 64u, 'Z');
        cpu.df = 0u;
        cpu.esi = sbuf + 64u;
        cpu.edi = sbuf + 65u;
        cpu.ecx = 15u;
        rep_movs(&cpu, 1u);
        int rle_ok = (cpu.ecx == 0u);
        for (uint32_t i = 0; i < 16u; ++i) {
            if (rd8(sbuf + 64u + i) != 'Z') rle_ok = 0;
        }
        CHECK(rle_ok, "rep_movs(1) preserved x86 forward-overlap RLE byte replication");

        /* rep_movsb left-shift overlap (edi < esi < edi + ecx) */
        for (uint32_t i = 0; i < 16u; ++i) wr8(sbuf + 80u + i, (uint8_t)('A' + i));
        cpu.df = 0u;
        cpu.esi = sbuf + 84u;
        cpu.edi = sbuf + 80u;
        cpu.ecx = 12u;
        rep_movs(&cpu, 1u);
        int lshift_ok = 1;
        for (uint32_t i = 0; i < 12u; ++i) {
            if (rd8(sbuf + 80u + i) != (uint8_t)('E' + i)) lshift_ok = 0;
        }
        CHECK(lshift_ok, "rep_movs(1) preserved left-shift overlapping forward copy via memmove");
        dw8_heap_free(sbuf);
    }

    /* 17. Test Batch 4 Boundary-Tag Coalescing Heap, MADV_DONTNEED, In-Place Realloc & Path Cache */
    {
        dw8_heap_stats_t hs0, hs_pin, hs_mid, hs_reused, hs_end;
        dw8_heap_get_stats(&hs0);

        uint32_t b0    = dw8_heap_alloc(160u * 1024u, 0);
        uint32_t b1    = dw8_heap_alloc(192u * 1024u, 0);
        uint32_t b2    = dw8_heap_alloc(160u * 1024u, 0);
        uint32_t b_pin = dw8_heap_alloc(64u, 1);
        dw8_heap_get_stats(&hs_pin);
        CHECK(b0 && b1 && b2 && b_pin && (((b0 | b1 | b2 | b_pin) & 15u) == 0u),
              "dw8_heap_alloc returned 16-byte aligned contiguous blocks");

        memset(DW8_PTR(b0), 0xA5, 160u * 1024u);
        memset(DW8_PTR(b1), 0xA5, 192u * 1024u);
        memset(DW8_PTR(b2), 0xA5, 160u * 1024u);

        /* Free outer blocks first, then middle block -> triggers both forward & backward O(1) coalescing + MADV_DONTNEED */
        int f0 = dw8_heap_free(b0);
        int f2 = dw8_heap_free(b2);
        int f1 = dw8_heap_free(b1);
        dw8_heap_get_stats(&hs_mid);
        CHECK(f0 && f1 && f2 &&
              (hs_mid.coalesce_merges - hs0.coalesce_merges) >= 2ull &&
              hs_mid.dontneed_calls > hs0.dontneed_calls &&
              (hs_mid.dontneed_bytes - hs0.dontneed_bytes) >= (480ull * 1024ull),
              "dw8_heap_free coalesced left+right neighbors into >512 KiB block and released pages via MADV_DONTNEED");

        /* Re-allocating 480 KiB must split and reuse b0 without advancing heap cursor */
        uint32_t big = dw8_heap_alloc(480u * 1024u, 1);
        dw8_heap_get_stats(&hs_reused);
        CHECK(big == b0 && hs_reused.cursor_va == hs_pin.cursor_va &&
              rd32(big) == 0u && rd32(big + 256u * 1024u) == 0u,
              "dw8_heap_alloc split coalesced higher-bin block at exact base VA without heap growth");

        dw8_heap_free(big);
        dw8_heap_free(b_pin);
        dw8_heap_get_stats(&hs_end);
        CHECK(hs_end.cursor_va == hs0.cursor_va,
              "dw8_heap_free contracted wilderness cursor back to pre-test watermark");

        /* In-place right-neighbor expansion in dw8_heap_realloc */
        uint32_t r0 = dw8_heap_alloc(128u, 0);
        uint32_t r1 = dw8_heap_alloc(256u, 0);
        uint32_t r_pin = dw8_heap_alloc(32u, 0);
        wr32(r0, 0xDEADBEEFu);
        memset((uint8_t *)DW8_PTR(r1), 0xCC, 256u);
        dw8_heap_free(r1);
        uint32_t r0_grown = dw8_heap_realloc(r0, 320u, 1);
        CHECK(r0_grown == r0 && rd32(r0_grown) == 0xDEADBEEFu && rd32(r0_grown + 200u) == 0u,
              "dw8_heap_realloc expanded in-place into free right neighbor and zero-initialized tail");
        dw8_heap_free(r0_grown);
        dw8_heap_free(r_pin);

        /* 64-round x 32-block mixed-size fragmentation stress test */
        dw8_heap_stats_t hs_stress0, hs_stress1;
        dw8_heap_get_stats(&hs_stress0);
        int stress_ok = 1;
        for (uint32_t round = 0; round < 64u; ++round) {
            uint32_t ptrs[32];
            for (uint32_t i = 0; i < 32u; ++i) {
                uint32_t sz = 32u + ((i * 1031u + round * 257u) & 0xFFFFu);
                ptrs[i] = dw8_heap_alloc(sz, 0);
                if (!ptrs[i] || (ptrs[i] & 15u) != 0u) { stress_ok = 0; break; }
                wr32(ptrs[i], 0xB4000000u | (round << 8) | i);
            }
            for (uint32_t i = 1; i < 32u; i += 2u) {
                if (!dw8_heap_free(ptrs[i])) stress_ok = 0;
            }
            for (uint32_t i = 0; i < 32u; i += 2u) {
                if (rd32(ptrs[i]) != (0xB4000000u | (round << 8) | i)) stress_ok = 0;
                if (!dw8_heap_free(ptrs[i])) stress_ok = 0;
            }
        }
        dw8_heap_get_stats(&hs_stress1);
        CHECK(stress_ok && hs_stress1.cursor_va == hs_stress0.cursor_va,
              "2,048 mixed-size interleaved alloc/free ops coalesced with zero watermark drift");

        /* Case-insensitive path cache hit & invalidation test on case-sensitive POSIX /tmp */
        char tmp_gdir[256], tmp_sub[300], tmp_file[340];
        snprintf(tmp_gdir, sizeof(tmp_gdir), "/tmp/dw8_pcache_%d", (int)getpid());
        snprintf(tmp_sub,  sizeof(tmp_sub),  "%s/ResDir", tmp_gdir);
        snprintf(tmp_file, sizeof(tmp_file), "%s/ActualAsset.BIN", tmp_sub);
        (void)mkdir(tmp_gdir, 0755);
        (void)mkdir(tmp_sub, 0755);
        FILE *tfp = fopen(tmp_file, "wb");
        if (tfp) {
            fwrite("DW8", 1, 3, tfp);
            fclose(tfp);
        }
        dw8_win32_set_game_dir(tmp_gdir);
        {
            char p_low[1024], p_up[1024], p_mix[1024];
            uint64_t lk0 = 0, ht0 = 0, lk1 = 0, ht1 = 0, lk2 = 0, ht2 = 0;
            dw8_win32_get_path_cache_stats(&lk0, &ht0, NULL);
            dw8_win32_resolve_path("C:\\DW8\\resdir\\actualasset.bin", p_low, sizeof(p_low), 0);
            dw8_win32_resolve_path("C:\\DW8\\RESDIR\\ACTUALASSET.BIN", p_up, sizeof(p_up), 0);
            dw8_win32_get_path_cache_stats(&lk1, &ht1, NULL);
            CHECK(strcmp(p_low, tmp_file) == 0 && strcmp(p_up, tmp_file) == 0 &&
                  (lk1 - lk0) == 2ull && (ht1 - ht0) == 1ull,
                  "Case-insensitive path cache resolved mixed-case ResDir/ActualAsset.BIN and hit on 2nd lookup");

            dw8_win32_invalidate_path_cache();
            dw8_win32_resolve_path("ReSdIr\\AcTuAlAsSeT.bIn", p_mix, sizeof(p_mix), 0);
            dw8_win32_get_path_cache_stats(&lk2, &ht2, NULL);
            CHECK(strcmp(p_mix, tmp_file) == 0 && (lk2 - lk1) == 1ull && (ht2 - ht1) == 0ull,
                  "dw8_win32_invalidate_path_cache evicted stale generation in O(1)");
        }
        (void)unlink(tmp_file);
        (void)rmdir(tmp_sub);
        (void)rmdir(tmp_gdir);
    }

    /* 18. Test Split .zip.001/.zip.002 Archive VFS Direct Mount + Deflate Extract + Real RAR5 Mount */
    {
        /* Minimal ZIP writer helper in memory */
        typedef struct {
            const char *name;
            const uint8_t *raw;
            size_t raw_len;
            uint16_t method;
        } syn_zfile_t;

        uint8_t payload_split[512];
        for (size_t i = 0; i < sizeof(payload_split); ++i) payload_split[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
        const char *deflate_str = "Dynasty Warriors 8 XLCE Deflate CRC32 Test Payload!";
        syn_zfile_t zfiles[2] = {
            { "DW8/LINKDATA_SPLIT.BIN", payload_split, sizeof(payload_split), 0u },
            { "DW8/RES/deflate.txt", (const uint8_t *)deflate_str, strlen(deflate_str), 8u }
        };

        /* Build both a Store+Deflate ZIP (for extraction) and a pure-Store ZIP (for direct mount) */
        for (int mode = 0; mode < 2; ++mode) {
            int num_f = (mode == 0) ? 2 : 1;
            uint8_t arc_buf[4096];
            uint8_t cd_buf[2048];
            size_t arc_pos = 0u, cd_pos = 0u;

            for (int fi = 0; fi < num_f; ++fi) {
                const syn_zfile_t *zf = &zfiles[fi];
                uint8_t comp_tmp[1024];
                const uint8_t *pdata = zf->raw;
                size_t psize = zf->raw_len;
                uint32_t fcrc = (uint32_t)crc32(0L, zf->raw, (uInt)zf->raw_len);

                if (zf->method == 8u) {
                    z_stream zs;
                    memset(&zs, 0, sizeof(zs));
                    deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
                    zs.next_in = (Bytef *)zf->raw;
                    zs.avail_in = (uInt)zf->raw_len;
                    zs.next_out = comp_tmp;
                    zs.avail_out = sizeof(comp_tmp);
                    deflate(&zs, Z_FINISH);
                    psize = sizeof(comp_tmp) - zs.avail_out;
                    deflateEnd(&zs);
                    pdata = comp_tmp;
                }

                uint32_t lhf_off = (uint32_t)arc_pos;
                size_t nlen = strlen(zf->name);
                /* LFH */
                uint8_t *lh = arc_buf + arc_pos;
                memset(lh, 0, 30);
                lh[0]=0x50; lh[1]=0x4B; lh[2]=0x03; lh[3]=0x04;
                lh[4]=20; lh[8]=(uint8_t)zf->method;
                memcpy(lh + 14, &fcrc, 4);
                uint32_t csz32 = (uint32_t)psize, usz32 = (uint32_t)zf->raw_len;
                memcpy(lh + 18, &csz32, 4);
                memcpy(lh + 22, &usz32, 4);
                uint16_t nlen16 = (uint16_t)nlen;
                memcpy(lh + 26, &nlen16, 2);
                arc_pos += 30u;
                memcpy(arc_buf + arc_pos, zf->name, nlen);
                arc_pos += nlen;
                memcpy(arc_buf + arc_pos, pdata, psize);
                arc_pos += psize;

                /* CD */
                uint8_t *cd = cd_buf + cd_pos;
                memset(cd, 0, 46);
                cd[0]=0x50; cd[1]=0x4B; cd[2]=0x01; cd[3]=0x02;
                cd[4]=20; cd[6]=20; cd[10]=(uint8_t)zf->method;
                memcpy(cd + 16, &fcrc, 4);
                memcpy(cd + 20, &csz32, 4);
                memcpy(cd + 24, &usz32, 4);
                memcpy(cd + 28, &nlen16, 2);
                memcpy(cd + 42, &lhf_off, 4);
                cd_pos += 46u;
                memcpy(cd_buf + cd_pos, zf->name, nlen);
                cd_pos += nlen;
            }
            uint32_t cd_off = (uint32_t)arc_pos;
            memcpy(arc_buf + arc_pos, cd_buf, cd_pos);
            arc_pos += cd_pos;

            /* EOCD */
            uint8_t *eo = arc_buf + arc_pos;
            memset(eo, 0, 22);
            eo[0]=0x50; eo[1]=0x4B; eo[2]=0x05; eo[3]=0x06;
            uint16_t cnt16 = (uint16_t)num_f;
            uint32_t cdsz32 = (uint32_t)cd_pos;
            memcpy(eo + 8,  &cnt16, 2);
            memcpy(eo + 10, &cnt16, 2);
            memcpy(eo + 12, &cdsz32, 4);
            memcpy(eo + 16, &cd_off, 4);
            arc_pos += 22u;

            /* Split cleanly right inside payload_split (offset 200) -> .zip.001 + .zip.002 */
            size_t split_at = 200u;
            char zdir[256], zp1[300], zp2[300], zout[300];
            snprintf(zdir, sizeof(zdir), "/tmp/dw8_ztest_%d_%d", (int)getpid(), mode);
            snprintf(zp1,  sizeof(zp1),  "%s/pack.zip.001", zdir);
            snprintf(zp2,  sizeof(zp2),  "%s/pack.zip.002", zdir);
            snprintf(zout, sizeof(zout), "%s/extracted", zdir);
            mkdir(zdir, 0755);
            FILE *f1 = fopen(zp1, "wb"); fwrite(arc_buf, 1, split_at, f1); fclose(f1);
            FILE *f2 = fopen(zp2, "wb"); fwrite(arc_buf + split_at, 1, arc_pos - split_at, f2); fclose(f2);

            dw8_archive_summary_t sum;
            int irc = dw8_archive_inspect(zp2, &sum);
            if (mode == 0) {
                CHECK(irc == 0 && sum.ok && sum.volume_count == 2 && !sum.direct_play_supported &&
                      sum.game_file_count == 2u,
                      "Split .zip.001/.zip.002 Store+Deflate archive inspected accurately from part .002");
                char eerr[256] = "";
                CHECK(dw8_archive_extract_start(zp2, zout, eerr, sizeof(eerr)) == 0,
                      "Started background Deflate+Store split ZIP extraction");
                int st = 0;
                for (int w = 0; w < 200; ++w) {
                    dw8_archive_extract_get_progress(&st, NULL, NULL, NULL, NULL, NULL, 0, NULL, 0);
                    if (st != DW8_EXTRACT_RUNNING) break;
                    struct timespec req = { 0, 10000000L };
                    nanosleep(&req, NULL);
                }
                char ex_split[340], ex_def[340];
                snprintf(ex_split, sizeof(ex_split), "%s/LINKDATA_SPLIT.BIN", zout);
                snprintf(ex_def,   sizeof(ex_def),   "%s/RES/deflate.txt", zout);
                FILE *df = fopen(ex_def, "rb");
                char rdbuf[128] = "";
                if (df) { fread(rdbuf, 1, sizeof(rdbuf) - 1, df); fclose(df); }
                CHECK(st == DW8_EXTRACT_DONE && strcmp(rdbuf, deflate_str) == 0,
                      "Background extractor auto-stripped DW8/ prefix and extracted Store+Deflate ZIP");
                unlink(ex_split);
                unlink(ex_def);
                char zout_res[320];
                snprintf(zout_res, sizeof(zout_res), "%s/RES", zout);
                rmdir(zout_res);
                rmdir(zout);
            } else {
                CHECK(irc == 0 && sum.ok && sum.volume_count == 2 && sum.direct_play_supported,
                      "Split Store .zip.001/.zip.002 reported direct_play_supported=1");
                dw8_win32_set_game_dir(zp2);
                CHECK(dw8_archive_is_mounted() == 1,
                      "dw8_win32_set_game_dir(.zip.002) normalized to .zip.001 and mounted VFS");
                uint32_t fn_cf = dw8_lookup_proc_address("KERNEL32.dll", "CreateFileA");
                uint32_t fn_rf = dw8_lookup_proc_address("KERNEL32.dll", "ReadFile");
                uint32_t fn_sp = dw8_lookup_proc_address("KERNEL32.dll", "SetFilePointerEx");
                uint32_t fn_ch = dw8_lookup_proc_address("KERNEL32.dll", "CloseHandle");
                uint32_t p_str = dw8_guest_strdup("C:\\DW8\\LINKDATA_SPLIT.BIN");
                push32(&cpu, 0u); push32(&cpu, 0x80u); push32(&cpu, 3u); push32(&cpu, 0u);
                push32(&cpu, 1u); push32(&cpu, 0x80000000u); push32(&cpu, p_str);
                push32(&cpu, 0x00401400u);
                dispatch(&cpu, fn_cf);
                uint32_t h_sp = cpu.eax;
                uint32_t rd_va = dw8_heap_alloc(256u, 1);
                uint32_t got_va = dw8_heap_alloc(4u, 1);
                push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 100u); push32(&cpu, h_sp);
                push32(&cpu, 0x00401404u);
                dispatch(&cpu, fn_sp);
                push32(&cpu, 0u); push32(&cpu, got_va); push32(&cpu, 256u); push32(&cpu, rd_va); push32(&cpu, h_sp);
                push32(&cpu, 0x00401408u);
                dispatch(&cpu, fn_rf);
                int seam_match = (rd32(got_va) == 256u &&
                                  memcmp(DW8_PTR(rd_va), payload_split + 100u, 256u) == 0);
                push32(&cpu, h_sp); push32(&cpu, 0x0040140Cu); dispatch(&cpu, fn_ch);
                CHECK(h_sp != 0xFFFFFFFFu && seam_match && cpu.esp == esp0,
                      "Win32 CreateFileA/SetFilePointerEx/ReadFile read across .zip.001/.zip.002 boundary");
                dw8_archive_unmount();
            }
            unlink(zp1);
            unlink(zp2);
            rmdir(zdir);
        }

        /* Optional live check against generated 20.16 GiB 6-volume RAR5 pack if present */
        const char *real_part3 = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_DataPack_v1.0.0/DW8_RP6_FullPack_v1.0.0.part3.rar";
        const char *real_ref_b1 = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8/LINKDATA1.BIN";
        if (access(real_part3, F_OK) == 0 && access(real_ref_b1, F_OK) == 0) {
            dw8_archive_summary_t rsum;
            CHECK(dw8_archive_inspect(real_part3, &rsum) == 0 && rsum.ok &&
                  rsum.format == DW8_ARC_FMT_RAR5 && rsum.volume_count == 6 &&
                  rsum.direct_play_supported == 1 && rsum.has_core_files == 1 &&
                  rsum.dpk_parts == 4 && rsum.dpk_entries == 12137ull,
                  "Real 6-volume RAR5 pack inspected (6 vols, Store, 4 DPK / 12137 DLC entries)");

            dw8_win32_set_game_dir(real_part3);
            CHECK(dw8_archive_is_mounted() == 1,
                  "Mounted 20.16 GiB 6-volume RAR5 pack directly from .part3.rar");

            dw8_pe_info_t rpe;
            memset(&rpe, 0, sizeof(rpe));
            CHECK(dw8_pe_load("/nonexistent_dir/Launch.exe", &rpe) == 0 &&
                  rpe.resolved_imports == 201u && rpe.total_imports == 201u,
                  "Loaded Launch.exe PE32 directly from RAR5 part4.rar (201/201 imports)");

            int dpk_parts = 0, dpk_entries = 0;
            dw8_vfs_get_dpk_stats(&dpk_parts, &dpk_entries);
            CHECK(dpk_parts == 4 && dpk_entries == 12137 &&
                  dw8_vfs_file_exists("RES/D00000E.bin") == 1,
                  "Mounted 4 nested DW8_DLC_00..03.dpk packs inside RAR5 (12,137 DLC entries)");

            /* Verify Win32 ReadFile across part4.rar -> part5.rar split boundary of LINKDATA1.BIN (1215796575) */
            uint32_t fn_cf = dw8_lookup_proc_address("KERNEL32.dll", "CreateFileA");
            uint32_t fn_sp = dw8_lookup_proc_address("KERNEL32.dll", "SetFilePointerEx");
            uint32_t fn_rf = dw8_lookup_proc_address("KERNEL32.dll", "ReadFile");
            uint32_t fn_sz = dw8_lookup_proc_address("KERNEL32.dll", "GetFileSizeEx");
            uint32_t fn_ch = dw8_lookup_proc_address("KERNEL32.dll", "CloseHandle");

            uint32_t b1_str = dw8_guest_strdup("C:\\DW8\\LINKDATA1.BIN");
            push32(&cpu, 0u); push32(&cpu, 0x80u); push32(&cpu, 3u); push32(&cpu, 0u);
            push32(&cpu, 1u); push32(&cpu, 0x80000000u); push32(&cpu, b1_str);
            push32(&cpu, 0x00401420u);
            dispatch(&cpu, fn_cf);
            uint32_t h_b1 = cpu.eax;
            uint32_t seam_off = 1215796575u - 64u;
            uint32_t dst_va = dw8_heap_alloc(128u, 1);
            uint32_t got_va = dw8_heap_alloc(4u, 1);
            push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, seam_off); push32(&cpu, h_b1);
            push32(&cpu, 0x00401424u);
            dispatch(&cpu, fn_sp);
            push32(&cpu, 0u); push32(&cpu, got_va); push32(&cpu, 128u); push32(&cpu, dst_va); push32(&cpu, h_b1);
            push32(&cpu, 0x00401428u);
            dispatch(&cpu, fn_rf);
            push32(&cpu, h_b1); push32(&cpu, 0x0040142Cu); dispatch(&cpu, fn_ch);

            uint8_t ref_seam[128];
            FILE *rfp = fopen(real_ref_b1, "rb");
            if (rfp) {
                fseeko(rfp, (off_t)seam_off, SEEK_SET);
                fread(ref_seam, 1, 128, rfp);
                fclose(rfp);
            }
            CHECK(h_b1 != 0xFFFFFFFFu && rd32(got_va) == 128u &&
                  memcmp(DW8_PTR(dst_va), ref_seam, 128u) == 0 && cpu.esp == esp0,
                  "LINKDATA1.BIN ReadFile crossed RAR5 part4->part5 volume split seam byte-for-byte");

            /* Verify SD movie fallback RES\H00000.bin -> RES/M00000.bin (688,072 bytes) inside RAR5 part6 */
            uint32_t mv_str = dw8_guest_strdup("RES\\H00000.bin");
            push32(&cpu, 0u); push32(&cpu, 0x80u); push32(&cpu, 3u); push32(&cpu, 0u);
            push32(&cpu, 1u); push32(&cpu, 0x80000000u); push32(&cpu, mv_str);
            push32(&cpu, 0x00401430u);
            dispatch(&cpu, fn_cf);
            uint32_t h_mv = cpu.eax;
            uint32_t mvsz_va = dw8_heap_alloc(8u, 1);
            push32(&cpu, mvsz_va); push32(&cpu, h_mv);
            push32(&cpu, 0x00401434u);
            dispatch(&cpu, fn_sz);
            push32(&cpu, h_mv); push32(&cpu, 0x00401438u); dispatch(&cpu, fn_ch);
            CHECK(h_mv != 0xFFFFFFFFu && rd64(mvsz_va) == 688072ull && cpu.esp == esp0,
                  "RES\\H00000.bin resolved to SD fallback RES/M00000.bin (688,072 B) in RAR5 part6");

            dw8_archive_unmount();
        }
    }

    /* 19. Integrated M0-M4 Y700 Subsystem Smoke Checks */
    {
        /* M1: SafeSEH table populated from Launch.exe LoadConfig (128 entries) */
        if (dw8_seh_is_safeseh_enabled && dw8_seh_get_safeseh_count) {
            CHECK(dw8_seh_is_safeseh_enabled() && dw8_seh_get_safeseh_count() == 128u,
                  "M1 SafeSEH table loaded from Launch.exe LoadConfig (128 handlers)");
        }

        /* M2: 640 MiB streaming isolation pool + level-transition reclamation + <2GiB guard */
        uint32_t sp_va = dw8_stream_pool_alloc(1024u * 1024u, 1);
        CHECK(sp_va >= DW8_STREAM_POOL_BASE && sp_va < DW8_STREAM_POOL_END &&
              dw8_stream_pool_size(sp_va) == 1024u * 1024u,
              "M2 640 MiB streaming isolation pool alloc/size");
        CHECK(dw8_stream_pool_free(sp_va) == 1, "M2 streaming pool free");
        dw8_mem_on_level_transition();
        CHECK(dw8_mem_check_guest_range(0x80000000ULL, 4096ULL) != 0 &&
              dw8_mem_check_guest_range(0x7FFF0000ULL, 4096ULL) == 0,
              "M2 <0x80000000 guest address boundary enforced");

        /* M4: Pack-7 5-layout UI glyph polarity switching */
        int saved_glyph = dw8_ui_get_glyph_layout();
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_TOUCH);
        CHECK(dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_TOUCH, "M4 glyph layout TOUCH");
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_XBOX);
        CHECK(dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_XBOX, "M4 glyph layout XBOX");
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_DUALSENSE);
        CHECK(dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_DUALSENSE, "M4 glyph layout DUALSENSE");
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L);
        CHECK(dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L, "M4 glyph layout GAMESIR_X5L");
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_ORIG);
        CHECK(dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_ORIG, "M4 glyph layout ORIG");
        dw8_ui_set_glyph_layout(saved_glyph);

#ifdef DW8_ENABLE_KTGL_HOOK
        /* M3 / Phase B M2.5: ktgl_hook 5-pass classification, 16:10 Vert+ source camera hook (<1e-5), dirty UBO coalescing */
        CHECK(dw8_ktgl_hook_init() >= 0, "M3 ktgl_hook initialized");
        dw8_ktgl_begin_frame(3040u, 1904u);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_SHADOW_LSP);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
        {
            float proj_in[16] = {0}, proj_out[16] = {0};
            proj_in[0] = 1.0f; proj_in[5] = 1.7777778f; proj_in[10] = 1.0f; proj_in[11] = 1.0f; proj_in[14] = -0.1f;
            int fixed = dw8_ktgl_on_set_transform(3u /* D3DTS_PROJECTION */, proj_in, proj_out);
            CHECK(fixed == 0 && proj_out[0] == proj_in[0],
                  "M2.5 ktgl_hook legacy SetTransform override stays pure passthrough (Vert+ moved to L_00515A60)");
        }
        {
            /* M2.5 (D-14): Verify dw8_ktgl_cam_persp_wrapper math precision < 1e-5, DW8_KTGL_VERT_PLUS=0 bypass, and guards */
            const char *prev_vp_env = getenv("DW8_KTGL_VERT_PLUS");
            char saved_vp_buf[32];
            int had_prev_vp = 0;
            if (prev_vp_env) {
                snprintf(saved_vp_buf, sizeof(saved_vp_buf), "%s", prev_vp_env);
                had_prev_vp = 1;
            }

            uint32_t cam_Scratch = dw8_heap_alloc(512u, 1);
            CHECK(cam_Scratch != 0u, "M2.5 allocated guest scratch for camera wrapper test");
            if (cam_Scratch != 0u) {
                const uint32_t mat_orig_va = cam_Scratch;
                const uint32_t mat_vert_va = cam_Scratch + 64u;
                const uint32_t mat_grd_va  = cam_Scratch + 128u;
                const uint32_t stk_top_va  = cam_Scratch + 480u;

                const float fovY_in   = 0.69813168f; /* 40 deg observed in S2/S3/S4/S5 */
                const float aspect_in = 16.0f / 9.0f;
                const float zn_in     = 64.0f;
                const float zf_in     = 80000.0f;
                const float scale_in  = 1.0f;
                const double a_base   = (double)aspect_in;
                const double a_out    = 3040.0 / 1904.0;
                const double sy_exp   = a_out / a_base;

                CPU cam_cpu;
                float m_orig[16] = {0}, m_vert[16] = {0};

                /* 1) Default unset (and DW8_KTGL_VERT_PLUS=0) bypass -> exact unmodified 16:9 RH perspective matrix */
                unsetenv("DW8_KTGL_VERT_PLUS");
                memset(&cam_cpu, 0, sizeof(cam_cpu));
                cam_cpu.esp = stk_top_va - 24u;
                cam_cpu.esi = mat_orig_va;
                wr32(cam_cpu.esp + 0u,  0x005159A6u);
                wrf32(cam_cpu.esp + 4u,  fovY_in);
                wrf32(cam_cpu.esp + 8u,  aspect_in);
                wrf32(cam_cpu.esp + 12u, zn_in);
                wrf32(cam_cpu.esp + 16u, zf_in);
                wrf32(cam_cpu.esp + 20u, scale_in);
                dw8_ktgl_cam_persp_wrapper(&cam_cpu);
                for (uint32_t k = 0; k < 16u; ++k) m_orig[k] = rdf32(mat_orig_va + k * 4u);
                const float exp_m11_orig = (float)(1.0 / tan(0.5 * (double)fovY_in));
                const float exp_m00_orig = (float)((double)exp_m11_orig / a_base);
                CHECK(cam_cpu.eax == mat_orig_va && cam_cpu.esp == (stk_top_va - 20u) &&
                      fabsf(m_orig[0] - exp_m00_orig) < 1e-5f &&
                      fabsf(m_orig[5] - exp_m11_orig) < 1e-5f &&
                      m_orig[11] == -1.0f && m_orig[15] == 0.0f,
                      "M2.5 DW8_KTGL_VERT_PLUS default unset bypasses wrapper unmodified (< 1e-5)");

                /* 2) Explicit opt-in DW8_KTGL_VERT_PLUS=1 -> preserves m00, scales m11 by A_out/A_base (~0.898109) */
                setenv("DW8_KTGL_VERT_PLUS", "1", 1);
                dw8_ktgl_frame_stats_t st_before, st_after;
                dw8_ktgl_get_stats(&st_before);
                memset(&cam_cpu, 0, sizeof(cam_cpu));
                cam_cpu.esp = stk_top_va - 24u;
                cam_cpu.esi = mat_vert_va;
                wr32(cam_cpu.esp + 0u,  0x005159A6u);
                wrf32(cam_cpu.esp + 4u,  fovY_in);
                wrf32(cam_cpu.esp + 8u,  aspect_in);
                wrf32(cam_cpu.esp + 12u, zn_in);
                wrf32(cam_cpu.esp + 16u, zf_in);
                wrf32(cam_cpu.esp + 20u, scale_in);
                dw8_ktgl_cam_persp_wrapper(&cam_cpu);
                dw8_ktgl_get_stats(&st_after);
                for (uint32_t k = 0; k < 16u; ++k) m_vert[k] = rdf32(mat_vert_va + k * 4u);

                const float err_m00 = fabsf(m_vert[0] - m_orig[0]);
                const float err_m11 = fabsf(m_vert[5] - (float)((double)m_orig[5] * sy_exp));
                const float err_m22 = fabsf(m_vert[10] - m_orig[10]);
                const float err_m32 = fabsf(m_vert[14] - m_orig[14]);
                float max_vert_err = err_m00;
                if (err_m11 > max_vert_err) max_vert_err = err_m11;
                if (err_m22 > max_vert_err) max_vert_err = err_m22;
                if (err_m32 > max_vert_err) max_vert_err = err_m32;
                printf("  [M2.5] Vert+ 16:10 math: m00=%.7f (orig=%.7f) m11=%.7f (orig*sy=%.7f) max_err=%.3e\n",
                       m_vert[0], m_orig[0], m_vert[5], (float)((double)m_orig[5] * sy_exp), max_vert_err);
                CHECK(max_vert_err < 1e-5f &&
                      m_vert[11] == -1.0f && m_vert[15] == 0.0f &&
                      st_after.vert_plus_cam_fixes == st_before.vert_plus_cam_fixes + 1u,
                      "M2.5 DW8_KTGL_VERT_PLUS=1 preserves horizontal FOV & expands vertical FOV +11.35% (< 1e-5)");

                /* 3) Guards: fovY <= 0.3f (0.27925f), fovY >= 2.5f (2.60f), and aspect == 1.0f (square RT) untouched */
                const float guard_cases[3][2] = {
                    { 0.27925268f, 16.0f / 9.0f },
                    { 2.60f,       16.0f / 9.0f },
                    { 1.04719758f, 1.0f         }
                };
                int guards_ok = 1;
                for (int gi = 0; gi < 3; ++gi) {
                    memset(&cam_cpu, 0, sizeof(cam_cpu));
                    cam_cpu.esp = stk_top_va - 24u;
                    cam_cpu.esi = mat_grd_va;
                    wr32(cam_cpu.esp + 0u,  0x005159A6u);
                    wrf32(cam_cpu.esp + 4u,  guard_cases[gi][0]);
                    wrf32(cam_cpu.esp + 8u,  guard_cases[gi][1]);
                    wrf32(cam_cpu.esp + 12u, 1.0f);
                    wrf32(cam_cpu.esp + 16u, 5000.0f);
                    wrf32(cam_cpu.esp + 20u, 1.0f);
                    dw8_ktgl_cam_persp_wrapper(&cam_cpu);
                    /* Stack args at entry_esp+4..8 (now cam_cpu.esp+0..4 after 4B ret pop) must remain untouched */
                    if (rdf32(stk_top_va - 20u) != guard_cases[gi][0] ||
                        rdf32(stk_top_va - 16u) != guard_cases[gi][1]) {
                        guards_ok = 0;
                    }
                }
                dw8_ktgl_get_stats(&st_before);
                CHECK(guards_ok && st_before.vert_plus_cam_fixes == st_after.vert_plus_cam_fixes,
                      "M2.5 Vert+ 0.3 < fovY < 2.5 & 1:1 square-aspect guards bypass untouched");

                dw8_heap_free(cam_Scratch);
            }
            if (had_prev_vp) setenv("DW8_KTGL_VERT_PLUS", saved_vp_buf, 1);
            else unsetenv("DW8_KTGL_VERT_PLUS");
        }
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_EFFECT);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
        CHECK(dw8_ktgl_is_3d_scene_ended() && dw8_ktgl_is_ui_pass(),
              "M3 ktgl_hook split 3D scene and 2D UI pass cleanly");
        {
            float c4[8] = {1,2,3,4, 5,6,7,8};
            uint32_t vs_min = 0, vs_cnt = 0, ps_min = 0, ps_cnt = 0;
            dw8_ktgl_const_set_vs_f(4u, c4, 2u);
            int dmask = dw8_ktgl_coalesce_dirty_constants(&vs_min, &vs_cnt, &ps_min, &ps_cnt);
            CHECK((dmask & 1) != 0 && vs_min == 4u && vs_cnt == 2u,
                  "M3 ktgl_hook coalesced dirty VS constant interval");
        }
        dw8_ktgl_end_frame();
        dw8_ktgl_hook_shutdown();
#endif

#ifdef DW8_HAVE_Y700_SCHED
        /* M4: Oryon 2+6 scheduler, 120Hz 2:1 ADPF target, rumble ring */
        CHECK(dw8_sched_init() == 0, "M4 Oryon 2+6 scheduler initialized");
        {
            dw8_cpu_topo_t topo;
            dw8_sched_get_topology(&topo);
            CHECK(topo.probed && dw8_sched_target_ns_for_fps(60) == DW8_ADPF_TARGET_60HZ_NS,
                  "M4 Oryon 2+6 topology & 60 FPS ADPF target (13.33 ms) verified");
            CHECK(dw8_rumble_push(12000u, 8000u, 50u) == 0, "M4 lock-free rumble push");
            dw8_rumble_event_t rev;
            CHECK(dw8_rumble_pop(&rev) == 1 && rev.left_motor == 12000u && rev.right_motor == 8000u,
                  "M4 lock-free rumble pop");
        }
        dw8_sched_shutdown();
#endif

#ifdef DW8_HAVE_Y700_TELEMETRY
        /* M4: Y700 thermal & power telemetry */
        CHECK(dw8_telemetry_init() == 0, "M4 Y700 telemetry initialized");
        {
            dw8_telemetry_snapshot_t snap;
            dw8_telemetry_poll_once(&snap);
            CHECK(snap.sample_count >= 1ull, "M4 Y700 telemetry snapshot sampled");
        }
        dw8_telemetry_shutdown();
#endif
    }

    dw8_dispatch_shutdown();
    dw8_mem_shutdown();
    printf("=== ALL SMOKE TESTS PASSED ===\n");
    return 0;
}
