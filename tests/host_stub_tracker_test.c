/*
 * tests/host_stub_tracker_test.c
 *
 * Double-blind unit, concurrency & fault-injection test for Stage 1b M1b.1
 * atomic Win32/D3D9/COM stub hit tracker and high_risk_hits == 0 exit gate.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_stub_tracker.h"
#include "../runtime/core/mem.h"
#include "../runtime/win32/win32_common.h"

const dw8_func_entry_t g_dw8_lifted_funcs[] = { { 0u, NULL } };
const uint32_t         g_dw8_lifted_count   = 0u;

typedef struct {
    int thread_id;
} worker_arg_t;

static void *concurrency_worker(void *arg) {
    worker_arg_t *wa = (worker_arg_t *)arg;
    const uint32_t caller = 0x00500000u + (uint32_t)(wa->thread_id * 0x100u);
    for (int i = 0; i < 50000; ++i) {
        int m = i % 3;
        if (m == 0) {
            dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, caller);
        } else if (m == 1) {
            dw8_stub_hit(DW8_STUB_D3D9DEV_GET_NUMBER_OF_SWAP_CHAINS, caller);
        } else {
            dw8_stub_hit(DW8_STUB_D3D9DEV_SET_LIGHT, caller);
        }
    }
    return NULL;
}

static char *read_file_text(const char *path) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    char *buf = (char *)malloc((size_t)sz + 1u);
    assert(buf != NULL);
    size_t got = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    assert(got == (size_t)sz);
    buf[got] = '\0';
    return buf;
}

static uint32_t invoke_stdcall_vmethod(CPU *c, uint32_t obj_va, uint32_t slot,
                                       uint32_t nargs, const uint32_t *args) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn_va = rd32(vtbl + slot * 4u);
    assert(fn_va >= DW8_COM_THUNK_BASE && fn_va < DW8_COM_THUNK_END);
    uint32_t saved_esp = c->esp;
    for (int i = (int)nargs - 1; i >= 0; --i) {
        push32(c, args[i]);
    }
    push32(c, obj_va);
    push32(c, 0x00412340u + slot); /* synthetic guest return EIP */
    dispatch(c, fn_va);
    assert(c->esp == saved_esp);
    return c->eax;
}

static uint32_t invoke_iat(CPU *c, const char *dll, const char *name,
                           uint32_t nargs, const uint32_t *args) {
    uint32_t thunk = dw8_lookup_proc_address(dll, name);
    assert(thunk >= DW8_IAT_THUNK_BASE && thunk < DW8_IAT_THUNK_END);
    uint32_t saved_esp = c->esp;
    for (int i = (int)nargs - 1; i >= 0; --i) {
        push32(c, args[i]);
    }
    push32(c, 0x00456780u);
    dispatch(c, thunk);
    assert(c->esp == saved_esp);
    return c->eax;
}

static void test_concurrency(void) {
    dw8_stub_reset();
    enum { NTHREADS = 8 };
    pthread_t ths[NTHREADS];
    worker_arg_t args[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        args[i].thread_id = i;
        assert(pthread_create(&ths[i], NULL, concurrency_worker, &args[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; ++i) {
        pthread_join(ths[i], NULL);
    }
    /* 50000 = 16667*2 + 16666 -> m=0:16667, m=1:16667, m=2:16666 */
    uint32_t eip_b = 0, eip_l = 0, eip_h = 0;
    assert(dw8_stub_get_hits(DW8_STUB_USER32_CHROME_NOOP, &eip_b) == 8ULL * 16667ULL);
    assert(dw8_stub_get_hits(DW8_STUB_D3D9DEV_GET_NUMBER_OF_SWAP_CHAINS, &eip_l) == 8ULL * 16667ULL);
    assert(dw8_stub_get_hits(DW8_STUB_D3D9DEV_SET_LIGHT, &eip_h) == 8ULL * 16666ULL);
    assert(dw8_stub_get_tier_hits(DW8_STUB_RISK_BENIGN) == 8ULL * 16667ULL);
    assert(dw8_stub_get_tier_hits(DW8_STUB_RISK_LOW) == 8ULL * 16667ULL);
    assert(dw8_stub_get_tier_hits(DW8_STUB_RISK_HIGH) == 8ULL * 16666ULL);
    assert(eip_b >= 0x00500000u && eip_l >= 0x00500000u && eip_h >= 0x00500000u);
    printf("[PASS] test_concurrency (8 threads x 50000 atomic hits)\n");
}

static void test_fault_injection_and_positive_control(void) {
    char json_fail[] = "/tmp/dw8_stub_fail.json";
    char json_pass[] = "/tmp/dw8_stub_pass.json";
    unlink(json_fail);
    unlink(json_pass);

    assert(dw8_mem_init() == 0);
    assert(dw8_dispatch_init() == 0);
    dw8_register_all_shims();

    uint32_t stack_bottom = 0;
    uint32_t stack_top = dw8_stack_alloc(0x10000u, &stack_bottom);
    uint32_t tib_va = dw8_tib_alloc(1u, stack_top, stack_bottom);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top - 0x400u;
    cpu.fs_base = tib_va;

    /* Create D3D9 -> Device -> OffscreenPlainSurface */
    uint32_t arg_ver = 32u;
    setenv("DW8_VK_DISABLE", "1", 1);
    uint32_t d3d_va = invoke_iat(&cpu, "d3d9.dll", "Direct3DCreate9", 1u, &arg_ver);
    assert(d3d_va != 0u);

    uint32_t pp_va = dw8_heap_alloc(64u, 1);
    uint32_t out_dev_va = dw8_heap_alloc(8u, 1);
    wr32(pp_va + 0u, 1280u);
    wr32(pp_va + 4u, 720u);
    wr32(pp_va + 8u, 22u);
    wr32(pp_va + 32u, 1u); /* Windowed */
    uint32_t cdev_args[6] = { 0u, 1u, 0u, 0x40u, pp_va, out_dev_va };
    assert(invoke_stdcall_vmethod(&cpu, d3d_va, 16u, 6u, cdev_args) == DW8_S_OK);
    uint32_t dev_va = rd32(out_dev_va);
    assert(dev_va != 0u);

    uint32_t out_surf_va = dw8_heap_alloc(8u, 1);
    uint32_t csurf_args[6] = { 16u, 16u, 22u, 2u, out_surf_va, 0u };
    assert(invoke_stdcall_vmethod(&cpu, dev_va, 36u, 6u, csurf_args) == DW8_S_OK);
    uint32_t surf_va = rd32(out_surf_va);
    assert(surf_va != 0u);

    /* ---- 1. POSITIVE CONTROL (benign & low-risk only) ---- */
    dw8_stub_reset();
    uint32_t a1[1] = { 1u };
    uint32_t a2[2] = { 0u, 0u };
    (void)invoke_stdcall_vmethod(&cpu, dev_va, 12u, 1u, a1);   /* ShowCursor (BENIGN) */
    (void)invoke_stdcall_vmethod(&cpu, dev_va, 15u, 0u, NULL); /* GetNumberOfSwapChains (LOW) */
    (void)invoke_iat(&cpu, "USER32.dll", "SetCursor", 1u, a1); /* BENIGN */
    (void)invoke_iat(&cpu, "WINMM.dll", "timeBeginPeriod", 1u, a1); /* BENIGN */
    (void)invoke_iat(&cpu, "USER32.dll", "FindWindowA", 2u, a2);    /* BENIGN */

    assert(dw8_stub_get_high_risk_hits() == 0ULL);
    assert(dw8_stub_get_tier_hits(DW8_STUB_RISK_LOW) == 1ULL);
    assert(dw8_stub_get_tier_hits(DW8_STUB_RISK_BENIGN) == 4ULL);
    setenv("DW8_STUB_REPORT_JSON", json_pass, 1);
    assert(dw8_stub_verify_and_report_exit() == 0);
    char *pass_txt = read_file_text(json_pass);
    assert(strstr(pass_txt, "\"ok\": true") != NULL);
    assert(strstr(pass_txt, "\"high_risk_hits\": 0") != NULL);
    free(pass_txt);
    printf("[PASS] positive control (high_risk_hits=0, low=1, benign=4, exit rc=0)\n");

    /* ---- 2. FAULT INJECTION (8 distinct HIGH-risk paths across D3D9, Win32, Dispatch) ---- */
    dw8_stub_reset();
    uint32_t z3[3] = { 0u, 0u, 0u };
    uint32_t z4[4] = { 0u, 0u, 0u, 0u };
    uint32_t z5[5] = { 0u, 0u, 0u, 0u, 0u };

    (void)invoke_stdcall_vmethod(&cpu, dev_va, 46u, 2u, z3);  /* MultiplyTransform */
    (void)invoke_stdcall_vmethod(&cpu, dev_va, 51u, 2u, z3);  /* SetLight */
    (void)invoke_stdcall_vmethod(&cpu, dev_va, 33u, 2u, z3);  /* GetFrontBufferData */
    (void)invoke_stdcall_vmethod(&cpu, dev_va, 115u, 3u, z3); /* DrawRectPatch */
    (void)invoke_stdcall_vmethod(&cpu, surf_va, 15u, 1u, z3); /* IDirect3DSurface9::GetDC */
    (void)invoke_iat(&cpu, "USER32.dll", "MessageBoxA", 4u, z4);
    (void)invoke_iat(&cpu, "WINMM.dll", "timeSetEvent", 5u, z5);

    /* Null COM method handler via dispatch() */
    uint32_t null_com_thunk = dw8_register_com_method("FakeIface", "NullMethod", NULL);
    {
        uint32_t saved_esp = cpu.esp;
        push32(&cpu, 0x00499990u);
        dispatch(&cpu, null_com_thunk);
        assert(cpu.esp == saved_esp + 4u);
        cpu.esp = saved_esp;
    }

    assert(dw8_stub_get_high_risk_hits() == 8ULL);
    uint32_t eip_light = 0u, eip_msg = 0u, eip_null = 0u;
    assert(dw8_stub_get_hits(DW8_STUB_D3D9DEV_SET_LIGHT, &eip_light) == 1ULL);
    assert(eip_light == 0x00412340u + 51u);
    assert(dw8_stub_get_hits(DW8_STUB_USER32_MESSAGEBOX_A, &eip_msg) == 1ULL);
    assert(eip_msg == 0x00456780u);
    assert(dw8_stub_get_hits(DW8_STUB_DISPATCH_NULL_COM_HANDLER, &eip_null) == 1ULL);
    assert(eip_null == 0x00499990u);

    setenv("DW8_STUB_REPORT_JSON", json_fail, 1);
    assert(dw8_stub_verify_and_report_exit() == -1);
    char *fail_txt = read_file_text(json_fail);
    assert(strstr(fail_txt, "\"ok\": false") != NULL);
    assert(strstr(fail_txt, "\"high_risk_hits\": 8") != NULL);
    assert(strstr(fail_txt, "IDirect3DDevice9::SetLight") != NULL);
    assert(strstr(fail_txt, "IDirect3DSurface9::GetDC") != NULL);
    assert(strstr(fail_txt, "USER32::MessageBoxA") != NULL);
    assert(strstr(fail_txt, "WINMM::timeSetEvent") != NULL);
    assert(strstr(fail_txt, "DISPATCH::NullComHandler") != NULL);
    free(fail_txt);
    printf("[PASS] fault injection (8/8 HIGH-risk stubs caught, exit rc=-1)\n");

    unlink(json_fail);
    unlink(json_pass);
    dw8_d3d9_shutdown();
    dw8_win32_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();
}

int main(void) {
    test_concurrency();
    test_fault_injection_and_positive_control();
    printf("[ALL PASS] host_stub_tracker_test passed cleanly.\n");
    return 0;
}
