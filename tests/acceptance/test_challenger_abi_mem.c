/*
 * tests/acceptance/test_challenger_abi_mem.c
 *
 * Gate 2 Challenger regression & boundary suite:
 *   1. Guest address boundary (<0x80000000, 0x7FFFFFF0, 0x80000000, 0xFFFFFFFF)
 *      & DW8_Y700_SIM_FAULT_INJECT=io_uring,addr_2gb
 *   2. TLSF + 640 MiB streaming pool saturation, checkerboard free & coalescing,
 *      realloc edge cases, and dw8_mem_on_level_transition() MADV_DONTNEED
 *   3. Concurrent 8-thread TLSF + Stream Pool + VFS + y700_sim stress
 *   4. SafeSEH invalid handler VA rejection (0xDEADBEEF & non-table .text VA)
 *   5. 4-step atomic save crash-recovery & Win32 disposition regressions:
 *      - OPEN_ALWAYS (4) / OPEN_EXISTING (3) must position fd at offset 0
 *      - CREATE_NEW (1) on existing save file must fail (not overwrite via .tmp)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cpu.h"
#include "dispatch.h"
#include "dw8_abi.h"
#include "mem.h"
#include "dw8_hooks.h"
#include "y700_sim.h"
#include "win32_common.h"
#include "seh_unwinder.h"

static int g_pass = 0;
static int g_fail = 0;

#define T_CHECK(cond, fmt, ...) do { \
    if (cond) { \
        __atomic_fetch_add(&g_pass, 1, __ATOMIC_RELAXED); \
    } else { \
        __atomic_fetch_add(&g_fail, 1, __ATOMIC_RELAXED); \
        fprintf(stderr, "[FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t g_valid_handler_hits = 0u;
static uint32_t g_invalid_handler_hits = 0u;

static void fake_valid_seh_handler(CPU *c) {
    __atomic_fetch_add(&g_valid_handler_hits, 1u, __ATOMIC_RELAXED);
    c->eax = DW8_EXCEPTION_CONTINUE_SEARCH;
    c->esp += 4u;
}

static void fake_invalid_seh_handler(CPU *c) {
    __atomic_fetch_add(&g_invalid_handler_hits, 1u, __ATOMIC_RELAXED);
    c->eax = DW8_EXCEPTION_CONTINUE_EXECUTION;
    c->esp += 4u;
}

const dw8_func_entry_t g_dw8_lifted_funcs[] = {
    { 0x00405000u, fake_valid_seh_handler },
    { 0x00405555u, fake_invalid_seh_handler },
    { 0x00406000u, fake_valid_seh_handler },
    { 0xDEADBEEFu, fake_invalid_seh_handler },
};
const uint32_t g_dw8_lifted_count =
    (uint32_t)(sizeof(g_dw8_lifted_funcs) / sizeof(g_dw8_lifted_funcs[0]));

static uint32_t call_stdcall(uint32_t thunk_va, CPU *c, const uint32_t *args, uint32_t nargs) {
    for (int i = (int)nargs - 1; i >= 0; --i) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFF0u);
    dispatch(c, thunk_va);
    return c->eax;
}

static void test_guest_addr_edges_and_fault_inject(void) {
    setenv("DW8_Y700_SIM", "1", 1);
    setenv("DW8_Y700_SIM_FAULT_INJECT", "io_uring,addr_2gb", 1);

    T_CHECK(dw8_mem_check_guest_range(0x7FFFFFF0ULL, 0x10ULL) == 0, "0x7FFFFFF0+0x10 allowed");
    T_CHECK(dw8_mem_check_guest_range(0x7FFFFFF0ULL, 0x11ULL) != 0, "0x7FFFFFF0+0x11 rejected");
    T_CHECK(dw8_mem_check_guest_range(0x80000000ULL, 0x01ULL) != 0, "0x80000000+1 rejected");
    T_CHECK(dw8_mem_check_guest_range(0xFFFFFFFFULL, 0x01ULL) != 0, "0xFFFFFFFF+1 rejected");
    T_CHECK(dw8_mem_check_guest_range(0xFFFFFFFFULL, 0x10ULL) != 0, "0xFFFFFFFF+0x10 wrap rejected");

    T_CHECK(dw8_mem_commit(0x7FFFFFF0u, 0x10u, DW8_PROT_RW) == 0, "commit 0x7FFFFFF0+0x10 ok");
    T_CHECK(dw8_mem_commit(0x7FFFFFF0u, 0x20u, DW8_PROT_RW) != 0, "commit crossing 0x80000000 rejected");
    T_CHECK(dw8_mem_commit(0x80000000u, 0x1000u, DW8_PROT_RW) != 0, "commit at 0x80000000 rejected");
    T_CHECK(dw8_mem_commit(0xFFFFFFFFu, 0x10u, DW8_PROT_RW) != 0, "commit at 0xFFFFFFFF rejected");

    T_CHECK(dw8_heap_alloc(0x7FFFFFF0u, 0) == 0u, "heap alloc 0x7FFFFFF0 rejected");
    T_CHECK(dw8_heap_alloc(0x80000000u, 0) == 0u, "heap alloc 0x80000000 rejected");
    T_CHECK(dw8_heap_alloc(0xFFFFFFFFu, 0) == 0u, "heap alloc 0xFFFFFFFF rejected");
    T_CHECK(dw8_stream_pool_alloc(0x80000000u, 0) == 0u, "stream alloc 0x80000000 rejected");
    T_CHECK(dw8_stream_pool_alloc(0xFFFFFFFFu, 0) == 0u, "stream alloc 0xFFFFFFFF rejected");

    uint32_t p = dw8_heap_alloc(128u, 1);
    T_CHECK(p != 0u && dw8_heap_realloc(p, 0x80000000u, 0) == 0u, "heap realloc 0x80000000 rejected");
    T_CHECK(dw8_heap_size(p) == 128u, "original block preserved after rejected realloc");
    T_CHECK(dw8_heap_free(p) == 1, "free original block after rejected realloc");

    errno = 0;
    T_CHECK(dw8_y700_sim_fault_io_uring() == -1 && errno == EACCES,
            "io_uring fault injection returns -1 with EACCES");
}

static void test_tlsf_and_stream_saturation(void) {
    uint32_t *ptrs = (uint32_t *)calloc(1024, sizeof(uint32_t));
    size_t n = 0;
    while (n < 1024) {
        uint32_t va = dw8_stream_pool_alloc(1024u * 1024u, 0);
        if (!va) break;
        T_CHECK(va >= DW8_STREAM_POOL_BASE && va + 1024u * 1024u <= DW8_STREAM_POOL_END,
                "stream ptr 0x%08X inside [0x58000000..0x80000000)", va);
        ((uint32_t *)DW8_PTR(va))[0] = (uint32_t)(0xA5000000u | n);
        ptrs[n++] = va;
    }
    T_CHECK(n >= 630u && n <= 640u, "640 MiB stream pool saturated near 640 MiB (got %zu)", n);
    T_CHECK(dw8_stream_pool_alloc(1024u * 1024u, 0) == 0u, "stream alloc fails cleanly when saturated");

    for (size_t i = 0; i < n; ++i) {
        T_CHECK(((uint32_t *)DW8_PTR(ptrs[i]))[0] == (uint32_t)(0xA5000000u | i), "stream payload intact %zu", i);
    }
    for (size_t i = 0; i < n; i += 2) {
        T_CHECK(dw8_stream_pool_free(ptrs[i]) == 1, "free even stream block %zu", i);
    }
    for (size_t i = 1; i < n; i += 2) {
        T_CHECK(dw8_stream_pool_free(ptrs[i]) == 1, "free odd stream block %zu", i);
    }
    free(ptrs);

    dw8_mem_on_level_transition();
    dw8_mem_gov_stats_t gov;
    dw8_mem_get_gov_stats(&gov);
    T_CHECK(gov.stream_dontneed_calls >= 1ULL && gov.stream_dontneed_bytes >= 600ULL * 1024ULL * 1024ULL,
            "dw8_mem_on_level_transition MADV_DONTNEED reclaimed stream pool");
    T_CHECK(gov.thp_advised_bytes >= 600ULL * 1024ULL * 1024ULL, "THP advised >= 600 MiB");

    uint32_t big = dw8_stream_pool_alloc(512u * 1024u * 1024u, 0);
    T_CHECK(big >= DW8_STREAM_POOL_BASE && big + 512u * 1024u * 1024u <= DW8_STREAM_POOL_END,
            "512 MiB allocation succeeded after full coalescing");
    T_CHECK(dw8_stream_pool_free(big) == 1, "freed 512 MiB coalesced block");

    uint32_t a = dw8_heap_alloc(64u, 1);
    uint32_t b = dw8_heap_alloc(512u, 0);
    uint32_t guard = dw8_heap_alloc(64u, 1);
    memset(DW8_PTR(a), 0x11, 64u);
    T_CHECK(dw8_heap_free(b) == 1, "free middle block b");
    uint32_t a2 = dw8_heap_realloc(a, 256u, 1);
    T_CHECK(a2 == a, "realloc expanded in-place into freed right neighbor");
    int zok = 1;
    for (size_t i = 0; i < 64u; ++i) if (rd8(a2 + (uint32_t)i) != 0x11) zok = 0;
    for (size_t i = 64u; i < 256u; ++i) if (rd8(a2 + (uint32_t)i) != 0x00) zok = 0;
    T_CHECK(zok, "realloc zero_init preserved old bytes and zeroed tail");
    T_CHECK(dw8_heap_free(a2) == 1 && dw8_heap_free(guard) == 1, "cleanup general heap");
}

typedef struct {
    int tid;
} stress_arg_t;

static void *mt_stress_worker(void *arg) {
    int id = ((stress_arg_t *)arg)->tid;
    uint32_t rng = (uint32_t)(0x9E3779B9u ^ (uint32_t)(id * 1664525u + 1u));
    uint32_t held[32] = {0};
    for (int iter = 0; iter < 500; ++iter) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        uint32_t slot = rng & 31u;
        if (held[slot]) {
            if ((rng & 0x100u) != 0u && held[slot] < DW8_STREAM_POOL_BASE) {
                uint32_t nsz = (rng % 8192u) + 16u;
                uint32_t np = dw8_heap_realloc(held[slot], nsz, 0);
                if (np) held[slot] = np;
            } else {
                dw8_heap_free(held[slot]);
                held[slot] = 0u;
            }
        } else {
            uint32_t sz = ((rng >> 8) % 65536u) + 16u;
            held[slot] = (rng & 0x200u) ? dw8_stream_pool_alloc(sz, 0) : dw8_heap_alloc(sz, 1);
            if (held[slot]) wr32(held[slot], (uint32_t)(id ^ iter));
        }
        if ((iter % 125) == 0 && id == 0) dw8_mem_on_level_transition();
        char out[512];
        dw8_win32_resolve_path("RES\\nonexistent_probe.bin", out, sizeof(out), 0);
        char sbuf[64];
        dw8_y700_sim_read_sysfs("/sys/class/thermal/thermal_zone67/temp", sbuf, sizeof(sbuf));
    }
    for (int i = 0; i < 32; ++i) {
        if (held[i]) dw8_heap_free(held[i]);
    }
    return NULL;
}

static void test_concurrent_tlsf_vfs_stress(void) {
    pthread_t th[8];
    stress_arg_t args[8];
    for (int i = 0; i < 8; ++i) {
        args[i].tid = i;
        T_CHECK(pthread_create(&th[i], NULL, mt_stress_worker, &args[i]) == 0, "spawn worker %d", i);
    }
    for (int i = 0; i < 8; ++i) pthread_join(th[i], NULL);
    dw8_mem_on_level_transition();
    T_CHECK(1, "8-thread TLSF/Stream/VFS stress completed");
}

static void test_safeseh_rejection(void) {
    uint32_t table[2] = { 0x00405000u, 0x00406000u };
    T_CHECK(dw8_seh_init_safeseh_table(table, 2u) == 0, "init SafeSEH table");
    T_CHECK(dw8_seh_is_valid_handler(0x00405000u) == 1, "valid SafeSEH VA accepted");
    T_CHECK(dw8_seh_is_valid_handler(0x00405555u) == 0, "non-table .text VA 0x00405555 rejected");
    T_CHECK(dw8_seh_is_valid_handler(0xDEADBEEFu) == 0, "0xDEADBEEF rejected");
    T_CHECK(dw8_seh_is_valid_handler(0x009E0000u) == 0, "outside .text VA rejected");

    uint32_t sb = 0, st = dw8_stack_alloc(0x40000u, &sb);
    uint32_t tib = dw8_tib_alloc(9001u, st, sb);
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = st - 0x100u;
    c.fs_base = tib;

    uint32_t reg_va = c.esp + 0x40u;
    uint32_t raise_thunk = dw8_lookup_proc_address("KERNEL32.dll", "RaiseException");
    uint32_t unwind_thunk = dw8_lookup_proc_address("KERNEL32.dll", "RtlUnwind");
    T_CHECK(raise_thunk != 0u && unwind_thunk != 0u, "SEH shims registered");

    g_invalid_handler_hits = 0u;
    g_valid_handler_hits = 0u;

    wr32(reg_va + 0u, 0xFFFFFFFFu);
    wr32(reg_va + 4u, 0xDEADBEEFu);
    FS_WR32(&c, 0x00u, reg_va);
    uint32_t rargs[4] = { 0x12345678u, 0u, 0u, 0u };
    call_stdcall(raise_thunk, &c, rargs, 4u);
    T_CHECK(g_invalid_handler_hits == 0u, "RaiseException blocked 0xDEADBEEF");

    uint32_t uargs[4] = { 0xFFFFFFFFu, 0u, 0u, 0x77u };
    call_stdcall(unwind_thunk, &c, uargs, 4u);
    T_CHECK(g_invalid_handler_hits == 0u, "RtlUnwind blocked 0xDEADBEEF");

    wr32(reg_va + 0u, 0xFFFFFFFFu);
    wr32(reg_va + 4u, 0x00405555u);
    FS_WR32(&c, 0x00u, reg_va);
    call_stdcall(raise_thunk, &c, rargs, 4u);
    T_CHECK(g_invalid_handler_hits == 0u, "RaiseException blocked non-table VA 0x00405555");

    wr32(reg_va + 0u, 0xFFFFFFFFu);
    wr32(reg_va + 4u, 0x00405000u);
    FS_WR32(&c, 0x00u, reg_va);
    call_stdcall(raise_thunk, &c, rargs, 4u);
    T_CHECK(g_valid_handler_hits == 1u, "Valid SafeSEH handler invoked");

    dw8_tib_free(tib);
    dw8_stack_free(sb, 0x40000u);
    dw8_seh_reset_safeseh_table();
}

static void test_atomic_save_regressions(void) {
    char tmp_dir[] = "/tmp/dw8_challenger_save_XXXXXX";
    T_CHECK(mkdtemp(tmp_dir) != NULL, "created temp save dir");
    dw8_win32_set_game_dir(tmp_dir);

    uint32_t sb = 0, st = dw8_stack_alloc(0x40000u, &sb);
    uint32_t tib = dw8_tib_alloc(9002u, st, sb);
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = st - 0x100u;
    c.fs_base = tib;

    uint32_t pCreateFileA = dw8_lookup_proc_address("KERNEL32.dll", "CreateFileA");
    uint32_t pWriteFile   = dw8_lookup_proc_address("KERNEL32.dll", "WriteFile");
    uint32_t pReadFile    = dw8_lookup_proc_address("KERNEL32.dll", "ReadFile");
    uint32_t pCloseHandle = dw8_lookup_proc_address("KERNEL32.dll", "CloseHandle");

    uint32_t g_path = dw8_guest_strdup("C:\\Users\\xx\\Documents\\TecmoKoei\\DW8\\Savedata\\save.dat");
    uint32_t g_buf  = dw8_heap_alloc(4096u, 1);
    uint32_t g_n    = dw8_heap_alloc(16u, 1);

    const char *v1 = "SAVE_V1_PAYLOAD";
    memcpy(DW8_PTR(g_buf), v1, strlen(v1));
    uint32_t cf_create_always[7] = { g_path, 0x40000000u, 0u, 0u, 2u /*CREATE_ALWAYS*/, 0x80u, 0u };
    uint32_t h1 = call_stdcall(pCreateFileA, &c, cf_create_always, 7u);
    T_CHECK(h1 != 0xFFFFFFFFu, "CreateFileA(CREATE_ALWAYS) v1");
    uint32_t wf1[5] = { h1, g_buf, (uint32_t)strlen(v1), g_n, 0u };
    T_CHECK(call_stdcall(pWriteFile, &c, wf1, 5u) == 1u, "WriteFile v1");
    T_CHECK(call_stdcall(pCloseHandle, &c, &h1, 1u) == 1u, "CloseHandle v1");

    const char *v2 = "SAVE_V2_LONGER_PAYLOAD";
    memcpy(DW8_PTR(g_buf), v2, strlen(v2));
    uint32_t h2 = call_stdcall(pCreateFileA, &c, cf_create_always, 7u);
    uint32_t wf2[5] = { h2, g_buf, (uint32_t)strlen(v2), g_n, 0u };
    T_CHECK(call_stdcall(pWriteFile, &c, wf2, 5u) == 1u, "WriteFile v2");
    T_CHECK(call_stdcall(pCloseHandle, &c, &h2, 1u) == 1u, "CloseHandle v2");

    char save_host[1024], tmp_host[1040];
    snprintf(save_host, sizeof(save_host), "%s/dw8_save/TecmoKoei/DW8/Savedata/save.dat", tmp_dir);
    snprintf(tmp_host, sizeof(tmp_host), "%s.tmp", save_host);

    /* Crash simulation: missing save.dat + stale partial .tmp -> must recover v1 from .bak */
    unlink(save_host);
    FILE *ft = fopen(tmp_host, "wb");
    if (ft) { fputs("CRASH_PARTIAL", ft); fclose(ft); }
    uint32_t cf_read[7] = { g_path, 0x80000000u, 1u, 0u, 3u /*OPEN_EXISTING*/, 0x80u, 0u };
    uint32_t hr = call_stdcall(pCreateFileA, &c, cf_read, 7u);
    T_CHECK(hr != 0xFFFFFFFFu, "CreateFileA recovered missing save.dat from .bak");
    memset(DW8_PTR(g_buf), 0, 128u);
    uint32_t rf[5] = { hr, g_buf, 128u, g_n, 0u };
    T_CHECK(call_stdcall(pReadFile, &c, rf, 5u) == 1u &&
            rd32(g_n) == strlen(v1) &&
            memcmp(DW8_PTR(g_buf), v1, strlen(v1)) == 0,
            "Recovered payload matches .bak v1");
    call_stdcall(pCloseHandle, &c, &hr, 1u);

    /* REGRESSION 1: OPEN_ALWAYS (4) on existing save.dat must position fd at offset 0 (not EOF) */
    const char *v3 = "V3_SHORT";
    memcpy(DW8_PTR(g_buf), v3, strlen(v3));
    uint32_t cf_open_always[7] = { g_path, 0x40000000u, 0u, 0u, 4u /*OPEN_ALWAYS*/, 0x80u, 0u };
    uint32_t h3 = call_stdcall(pCreateFileA, &c, cf_open_always, 7u);
    T_CHECK(h3 != 0xFFFFFFFFu, "CreateFileA(OPEN_ALWAYS) succeeded");
    uint32_t wf3[5] = { h3, g_buf, (uint32_t)strlen(v3), g_n, 0u };
    T_CHECK(call_stdcall(pWriteFile, &c, wf3, 5u) == 1u, "WriteFile OPEN_ALWAYS");
    T_CHECK(call_stdcall(pCloseHandle, &c, &h3, 1u) == 1u, "CloseHandle OPEN_ALWAYS");

    FILE *fs = fopen(save_host, "rb");
    char check_buf[128] = {0};
    size_t got_len = fs ? fread(check_buf, 1, sizeof(check_buf) - 1, fs) : 0;
    if (fs) fclose(fs);
    T_CHECK(got_len >= strlen(v3) && memcmp(check_buf, v3, strlen(v3)) == 0,
            "REGRESSION: OPEN_ALWAYS must write at offset 0 (got len=%zu '%s')", got_len, check_buf);

    /* REGRESSION 2: CREATE_NEW (1) on existing save.dat must fail (not overwrite via .tmp) */
    uint32_t cf_create_new[7] = { g_path, 0x40000000u, 0u, 0u, 1u /*CREATE_NEW*/, 0x80u, 0u };
    uint32_t h_dup = call_stdcall(pCreateFileA, &c, cf_create_new, 7u);
    T_CHECK(h_dup == 0xFFFFFFFFu,
            "REGRESSION: CREATE_NEW on existing atomic save must fail (got 0x%08X)", h_dup);
    if (h_dup != 0xFFFFFFFFu) {
        call_stdcall(pCloseHandle, &c, &h_dup, 1u);
    }

    char rm_cmd[1200];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmp_dir);
    (void)system(rm_cmd);
    dw8_heap_free(g_path);
    dw8_heap_free(g_buf);
    dw8_heap_free(g_n);
    dw8_tib_free(tib);
    dw8_stack_free(sb, 0x40000u);
}

int main(void) {
    printf("=== DW8-Recomp Challenger Boundary & Regression Suite ===\n");
    T_CHECK(dw8_mem_init() == 0, "dw8_mem_init");
    T_CHECK(dw8_dispatch_init() == 0, "dw8_dispatch_init");
    dw8_register_all_shims();

    test_guest_addr_edges_and_fault_inject();
    test_tlsf_and_stream_saturation();
    test_concurrent_tlsf_vfs_stress();
    test_safeseh_rejection();
    test_atomic_save_regressions();

    dw8_win32_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

    printf("=== Challenger Suite Summary: PASS=%d FAIL=%d ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
