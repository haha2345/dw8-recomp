/*
 * host_pc/smoke_test.c
 *
 * Standalone runtime & PE loader verification harness (does not require
 * libdw8_lifted.a; provides a small stub lifted table).
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/win32/win32_common.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(int argc, char **argv) {
    const char *exe_path = (argc > 1)
        ? argv[1]
        : "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe";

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

    dw8_dispatch_shutdown();
    dw8_mem_shutdown();
    printf("=== ALL SMOKE TESTS PASSED ===\n");
    return 0;
}
