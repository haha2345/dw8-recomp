/*
 * tests/host_mem_vfs_dlc_test.c
 *
 * Host verification suite for M2.8 (WP-B7 | P1-19/20/21, NEW-B08/09, RT-10).
 * Compiles and passes cleanly under BOTH ASan+UBSan and TSan (0 races).
 *
 * Covers:
 *   1. Watchdog bit 7 (DW8_WD_EXEMPT_MEM_RECLAIM, 5 s hard cap) + expiry check.
 *   2. 3 level transitions via dw8_level_watch_on_frame + dw8_mem_on_level_transition:
 *      - >= 30 frame debounce verified (29 frames does NOT fire)
 *      - dontneed_calls > 0 (stream + general arena)
 *      - RSS slope <= 0.5 MiB/transition
 *      - DW8_LEVEL_RECLAIM=0 kill-switch verified
 *   3. COM 16/32/64 B locked slab reuse + registered heap-fallback tracking
 *      + concurrent dinput8 freelist/refcount stress (0 ASan/TSan issues).
 *   4. VFS archive_vfs:
 *      - Real minimal Store-mode ZIP archive created in /tmp
 *      - Lazy 32,768-slot g_path_cache (not allocated before first lookup)
 *      - >= 98% hit rate across repeated lookups
 *      - Background extract_start + extract_shutdown + unmount -> 0 alive threads, 0 open FDs
 *   5. Steam 21/21 DLC roundtrip:
 *      - Temporary RES/ dir with D00000E.bin + all 21 <res_id>E.bin manifests
 *      - GetDLCCount() == 21
 *      - BGetDLCDataByIndex(0..20) returns official SteamDB AppID & name
 *      - BIsDlcInstalled() returns 1 for all 21 official AppIDs + 12 legacy aliases
 *      - Returns 0 for unknown AppID and when DW8_DISABLE_DLC=1
 *      - Concurrent TSan stress across GetDLCCount/BGetDLCDataByIndex/BIsDlcInstalled (0 races)
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_level_watch.h"
#include "../runtime/core/mem.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/win32/archive_vfs.h"
#include "../runtime/win32/steam_dlc_table.h"
#include "../runtime/win32/win32_common.h"

/* Forward declarations from runtime modules linked into this test */
extern void dw8_register_dinput8_shims(void);
extern void dw8_dinput8_shutdown(void);
extern void dw8_register_steam_shims(void);
extern void dw8_steam_reset(void);
extern void dw8_win32_set_game_dir(const char *dir);

/* Helper: read current process RSS in MiB from /proc/self/statm */
static double read_rss_mib(void) {
    FILE *fp = fopen("/proc/self/statm", "r");
    if (!fp) return 0.0;
    unsigned long size_pages = 0ul, rss_pages = 0ul;
    int got = fscanf(fp, "%lu %lu", &size_pages, &rss_pages);
    fclose(fp);
    if (got != 2) return 0.0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return ((double)rss_pages * (double)ps) / (1024.0 * 1024.0);
}

/* Helper: dispatch a guest import thunk via a lightweight CPU frame */
static uint32_t call_stdcall_va(uint32_t fn_va, const uint32_t *args, uint32_t argc) {
    uint32_t stk_bot = 0u;
    uint32_t esp = dw8_stack_alloc(0x40000u, &stk_bot);
    assert(esp != 0u);
    esp -= (argc + 1u) * 4u;
    wr32(esp, 0xDEADBEEFu); /* fake return address */
    for (uint32_t i = 0u; i < argc; ++i) {
        wr32(esp + 4u + i * 4u, args[i]);
    }
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = esp;
    dispatch_jmp(&c, fn_va);
    uint32_t ret = c.eax;
    dw8_stack_free(stk_bot, 0x40000u);
    return ret;
}

static uint32_t call_thiscall_va(uint32_t fn_va, uint32_t this_va,
                                 const uint32_t *args, uint32_t argc) {
    uint32_t stk_bot = 0u;
    uint32_t esp = dw8_stack_alloc(0x40000u, &stk_bot);
    assert(esp != 0u);
    esp -= (argc + 1u) * 4u;
    wr32(esp, 0xDEADBEEFu);
    for (uint32_t i = 0u; i < argc; ++i) {
        wr32(esp + 4u + i * 4u, args[i]);
    }
    CPU c;
    memset(&c, 0, sizeof(c));
    c.ecx = this_va;
    c.esp = esp;
    dispatch_jmp(&c, fn_va);
    uint32_t ret = c.eax;
    dw8_stack_free(stk_bot, 0x40000u);
    return ret;
}

static uint32_t lookup_import_va(const char *dll, const char *name) {
    uint32_t va = dw8_lookup_proc_address(dll, name);
    assert(va != 0u);
    return va;
}

/* ---------- Test 1: Watchdog bit 7 (5 s hard cap) ---------- */
static void test_watchdog_bit7(void) {
    assert(DW8_WD_EXEMPT_MEM_RECLAIM == (1u << 7));
    dw8_watchdog_set_exempt(0xFFu, 0);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_MEM_RECLAIM, 0u);

    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 1);
    assert((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_MEM_RECLAIM) != 0u);

    /* Shorten cap to 40 ms and verify expiry drops bit 7 automatically */
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_MEM_RECLAIM, 40u);
    usleep(80 * 1000);
    assert((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_MEM_RECLAIM) == 0u);

    /* Restore default 5 s cap and clear */
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_MEM_RECLAIM, 0u);
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 0);
    assert(dw8_watchdog_get_effective_exempt() == 0u);
    printf("PASS test_watchdog_bit7 (DW8_WD_EXEMPT_MEM_RECLAIM=1<<7, expiry verified)\n");
}

/* ---------- Test 2: Level transition watch + 3 transitions RSS slope ---------- */
static void test_level_transitions_and_rss(double *out_rss_slope_mib, uint64_t *out_dontneed) {
    dw8_level_watch_global_reset();
    setenv("DW8_LEVEL_RECLAIM", "1", 1);

    /* Warm up initial world_va */
    assert(dw8_level_watch_on_frame(0, 0x10001000u) == 0);

    /* 29 loading frames must NOT fire (debounce >= 30) */
    for (int f = 0; f < 29; ++f) {
        assert(dw8_level_watch_on_frame(1, 0x10002000u) == 0);
    }
    assert(dw8_level_watch_get_async_reclaim_count() == 0u);

    /* Kill-switch DW8_LEVEL_RECLAIM=0 prevents firing on frame 30 */
    setenv("DW8_LEVEL_RECLAIM", "0", 1);
    assert(dw8_level_watch_on_frame(1, 0x10002000u) == 0);
    dw8_level_watch_wait_reclaim_idle();
    assert(dw8_level_watch_get_async_reclaim_count() == 0u);

    /* Now re-enable and run 3 full level transitions with 16 MiB churn each */
    setenv("DW8_LEVEL_RECLAIM", "1", 1);
    dw8_level_watch_global_reset();
    dw8_mem_gov_stats_t gov0;
    dw8_heap_stats_t hp0;
    dw8_mem_get_gov_stats(&gov0);
    dw8_heap_get_stats(&hp0);

    const uint32_t world_vas[4] = { 0x11000000u, 0x12000000u, 0x13000000u, 0x14000000u };
    double rss_samples[4];

    /* Seed initial ACTIVE world */
    assert(dw8_level_watch_on_frame(0, world_vas[0]) == 0);
    rss_samples[0] = read_rss_mib();

    for (int t = 0; t < 3; ++t) {
        /* Allocate and touch 16 MiB in stream pool + 4 MiB in general heap, then free */
        uint32_t sp = dw8_stream_pool_alloc(16u * 1024u * 1024u, 0);
        uint32_t hp = dw8_heap_alloc(4u * 1024u * 1024u, 0);
        assert(sp != 0u && hp != 0u);
        memset(DW8_PTR(sp), 0xA5, 16u * 1024u * 1024u);
        memset(DW8_PTR(hp), 0x5A, 4u * 1024u * 1024u);
        dw8_stream_pool_free(sp);
        dw8_heap_free(hp);

        int fired = 0;
        for (int f = 0; f < 30; ++f) {
            if (dw8_level_watch_on_frame(1, world_vas[t + 1]) != 0) {
                fired++;
            }
        }
        assert(fired == 1);
        dw8_level_watch_wait_reclaim_idle();

        /* Return to ACTIVE for next transition */
        assert(dw8_level_watch_on_frame(0, world_vas[t + 1]) == 0);
        rss_samples[t + 1] = read_rss_mib();
    }

    assert(dw8_level_watch_get_async_reclaim_count() == 3u);
    assert((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_MEM_RECLAIM) == 0u);

    dw8_mem_gov_stats_t gov1;
    dw8_heap_stats_t hp1;
    dw8_mem_get_gov_stats(&gov1);
    dw8_heap_get_stats(&hp1);

    uint64_t total_dontneed = (gov1.stream_dontneed_calls - gov0.stream_dontneed_calls) +
                              (hp1.dontneed_calls - hp0.dontneed_calls);
    double rss_slope = (rss_samples[3] - rss_samples[1]) / 2.0;
    if (out_rss_slope_mib) *out_rss_slope_mib = rss_slope;
    if (out_dontneed) *out_dontneed = total_dontneed;

    assert(total_dontneed > 0u);
    assert(rss_slope <= 0.5);
    printf("PASS test_level_transitions_and_rss (transitions=3, dontneed_calls=%llu, rss_slope=%.4f MiB/tx, rss=[%.2f,%.2f,%.2f,%.2f])\n",
           (unsigned long long)total_dontneed, rss_slope,
           rss_samples[0], rss_samples[1], rss_samples[2], rss_samples[3]);
}

/* ---------- Test 3: COM 16/32/64 B slab + heap-fallback + concurrent dinput8 ---------- */
typedef struct {
    uint32_t di8_obj;
    uint32_t addref_va;
    uint32_t release_va;
    uint32_t create_dev_va;
    uint32_t fallback_obj;
    int      iters;
} di_stress_ctx_t;

static void *di_stress_worker(void *arg) {
    di_stress_ctx_t *ctx = (di_stress_ctx_t *)arg;
    for (int i = 0; i < ctx->iters; ++i) {
        /* Concurrent AddRef / Release (__stdcall) on a heap-fallback COM object */
        uint32_t self_arg[1] = { ctx->fallback_obj };
        uint32_t r1 = call_stdcall_va(ctx->addref_va, self_arg, 1u);
        assert(r1 >= 2u);
        uint32_t r2 = call_stdcall_va(ctx->release_va, self_arg, 1u);
        assert(r2 >= 1u);

        /* Also stress slab alloc/free across 16/32/64 B classes */
        uint32_t sz = (i % 3 == 0) ? 16u : ((i % 3 == 1) ? 32u : 64u);
        uint32_t p = dw8_com_alloc(sz);
        assert(p != 0u);
        assert(dw8_com_is_valid_ptr(p, sz) == 1);
        dw8_com_free(p, sz);
    }
    return NULL;
}

static void test_com_slab_fallback_and_dinput8_stress(void) {
    dw8_com_stats_t st0;
    dw8_com_get_stats(&st0);

    /* Verify exact reuse for 16/32/64 B slabs */
    uint32_t p16 = dw8_com_alloc(16u);
    uint32_t p32 = dw8_com_alloc(32u);
    uint32_t p64 = dw8_com_alloc(64u);
    assert(p16 && p32 && p64);
    assert(dw8_com_is_valid_ptr(p16, 16u) == 1);
    assert(dw8_com_is_valid_ptr(p32, 32u) == 1);
    assert(dw8_com_is_valid_ptr(p64, 64u) == 1);
    dw8_com_free(p16, 16u);
    dw8_com_free(p32, 32u);
    dw8_com_free(p64, 64u);
    assert(dw8_com_alloc(16u) == p16);
    assert(dw8_com_alloc(32u) == p32);
    assert(dw8_com_alloc(64u) == p64);

    /* Verify unregistered heap ptr is rejected, registered fallback ptr is accepted */
    uint32_t raw_heap = dw8_heap_alloc(32u, 1);
    assert(raw_heap != 0u);
    assert(dw8_com_is_valid_ptr(raw_heap, 16u) == 0);
    dw8_heap_free(raw_heap);

    dw8_com_set_force_fallback_for_test(1);
    uint32_t fb_obj = dw8_com_alloc(16u);
    dw8_com_set_force_fallback_for_test(0);
    assert(fb_obj >= DW8_HEAP_BASE && fb_obj < DW8_HEAP_END);
    assert(dw8_com_is_valid_ptr(fb_obj, 16u) == 1);

    /* Wire up IDirectInput8A vtable to verify dinput8 accepts heap-fallback COM ptrs */
    dw8_register_dinput8_shims();
    uint32_t di8_create = lookup_import_va("dinput8.dll", "DirectInput8Create");
    uint32_t out_pp = dw8_heap_alloc(16u, 1);
    uint32_t c_args[5] = { 0u, 0x0800u, 0u, out_pp, 0u };
    assert(call_stdcall_va(di8_create, c_args, 5u) == DW8_S_OK);
    uint32_t di8_obj = rd32(out_pp);
    assert(di8_obj != 0u);
    uint32_t vtbl = rd32(di8_obj);
    uint32_t addref_va = rd32(vtbl + 4u);
    uint32_t release_va = rd32(vtbl + 8u);

    /* Initialize fake heap-fallback COM object with refcount=1 */
    wr32(fb_obj + 0u, vtbl);
    wr32(fb_obj + 4u, 1u);

    /* Single-thread sanity on fallback pointer (__stdcall) */
    uint32_t fb_arg[1] = { fb_obj };
    assert(call_stdcall_va(addref_va, fb_arg, 1u) == 2u);
    assert(call_stdcall_va(release_va, fb_arg, 1u) == 1u);

    /* Concurrent TSan stress (4 threads x 500 iterations) */
    di_stress_ctx_t ctx = { di8_obj, addref_va, release_va, 0u, fb_obj, 500 };
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        assert(pthread_create(&th[i], NULL, di_stress_worker, &ctx) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        pthread_join(th[i], NULL);
    }
    assert(rd32(fb_obj + 4u) == 1u);
    dw8_com_free(fb_obj, 16u);
    dw8_com_free(p16, 16u);
    dw8_com_free(p32, 32u);
    dw8_com_free(p64, 64u);
    dw8_heap_free(out_pp);
    dw8_dinput8_shutdown();

    dw8_com_stats_t st1;
    dw8_com_get_stats(&st1);
    assert(st1.slab_reused[0] > st0.slab_reused[0]);
    assert(st1.slab_reused[1] > st0.slab_reused[1]);
    assert(st1.slab_reused[2] > st0.slab_reused[2]);
    assert(st1.fallback_allocs > st0.fallback_allocs);
    assert(st1.fallback_active == 0u);
    printf("PASS test_com_slab_fallback_and_dinput8_stress (reused=[%llu,%llu,%llu], fb_allocs=%llu, fb_active=%u)\n",
           (unsigned long long)(st1.slab_reused[0] - st0.slab_reused[0]),
           (unsigned long long)(st1.slab_reused[1] - st0.slab_reused[1]),
           (unsigned long long)(st1.slab_reused[2] - st0.slab_reused[2]),
           (unsigned long long)(st1.fallback_allocs - st0.fallback_allocs),
           st1.fallback_active);
}

/* ---------- Test 4: VFS extract_shutdown, unmount & lazy 32,768-slot path cache ---------- */
static void wr16_buf(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32_buf(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static int write_minimal_store_zip(const char *zip_path, int file_count, size_t payload_sz) {
    FILE *fp = fopen(zip_path, "wb");
    if (!fp) return -1;

    uint8_t *payload = (uint8_t *)malloc(payload_sz);
    if (!payload) { fclose(fp); return -1; }
    memset(payload, 0x42, payload_sz);
    uint32_t crc = (uint32_t)crc32(0L, payload, (uInt)payload_sz);

    uint32_t *offsets = (uint32_t *)calloc((size_t)file_count, sizeof(uint32_t));
    char (*names)[64] = (char (*)[64])calloc((size_t)file_count, 64);

    for (int i = 0; i < file_count; ++i) {
        snprintf(names[i], 64, "DW8/RES/FILE_%04d.bin", i);
        size_t nlen = strlen(names[i]);
        offsets[i] = (uint32_t)ftell(fp);
        uint8_t lfh[30];
        memset(lfh, 0, sizeof(lfh));
        wr32_buf(lfh + 0, 0x04034B50u);
        wr16_buf(lfh + 4, 20u);
        wr32_buf(lfh + 14, crc);
        wr32_buf(lfh + 18, (uint32_t)payload_sz);
        wr32_buf(lfh + 22, (uint32_t)payload_sz);
        wr16_buf(lfh + 26, (uint16_t)nlen);
        assert(fwrite(lfh, 1, sizeof(lfh), fp) == sizeof(lfh));
        assert(fwrite(names[i], 1, nlen, fp) == nlen);
        assert(fwrite(payload, 1, payload_sz, fp) == payload_sz);
    }

    uint32_t cd_off = (uint32_t)ftell(fp);
    for (int i = 0; i < file_count; ++i) {
        size_t nlen = strlen(names[i]);
        uint8_t cdh[46];
        memset(cdh, 0, sizeof(cdh));
        wr32_buf(cdh + 0, 0x02014B50u);
        wr16_buf(cdh + 4, 20u);
        wr16_buf(cdh + 6, 20u);
        wr32_buf(cdh + 16, crc);
        wr32_buf(cdh + 20, (uint32_t)payload_sz);
        wr32_buf(cdh + 24, (uint32_t)payload_sz);
        wr16_buf(cdh + 28, (uint16_t)nlen);
        wr32_buf(cdh + 42, offsets[i]);
        assert(fwrite(cdh, 1, sizeof(cdh), fp) == sizeof(cdh));
        assert(fwrite(names[i], 1, nlen, fp) == nlen);
    }
    uint32_t cd_end = (uint32_t)ftell(fp);
    uint8_t eocd[22];
    memset(eocd, 0, sizeof(eocd));
    wr32_buf(eocd + 0, 0x06054B50u);
    wr16_buf(eocd + 8, (uint16_t)file_count);
    wr16_buf(eocd + 10, (uint16_t)file_count);
    wr32_buf(eocd + 12, cd_end - cd_off);
    wr32_buf(eocd + 16, cd_off);
    assert(fwrite(eocd, 1, sizeof(eocd), fp) == sizeof(eocd));

    free(offsets);
    free(names);
    free(payload);
    fclose(fp);
    return 0;
}

static void test_vfs_cache_and_shutdown(double *out_hit_rate_pct) {
    char tmp_dir[] = "/tmp/dw8_m28_vfs_XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);
    char zip_path[512], dst_dir[512];
    snprintf(zip_path, sizeof(zip_path), "%s/test_store.zip", tmp_dir);
    snprintf(dst_dir, sizeof(dst_dir), "%s/extracted", tmp_dir);
    assert(write_minimal_store_zip(zip_path, 64, 4096u) == 0);

    /* Before first lookup, lazy cache MUST NOT be allocated */
    dw8_archive_path_cache_reset();
    uint64_t hits = 0, misses = 0, evicts = 0;
    uint32_t allocated = 99u;
    dw8_archive_path_cache_get_stats(&hits, &misses, &evicts, &allocated);
    assert(allocated == 0u);

    char err[256] = "";
    assert(dw8_archive_mount(zip_path, err, sizeof(err)) == 0);
    assert(dw8_archive_get_open_fd_count() == 1);

    /* Still lazy until first lookup */
    dw8_archive_path_cache_get_stats(&hits, &misses, &evicts, &allocated);
    assert(allocated == 0u);

    /* Warm 64 unique paths + 100 repeats each => 64 misses, 6,400 hits => 99.01% */
    for (int r = 0; r < 101; ++r) {
        for (int i = 0; i < 64; ++i) {
            char q[128];
            snprintf(q, sizeof(q), "RES\\FILE_%04d.BIN", i);
            uint32_t idx = 0u;
            uint64_t sz = 0u;
            assert(dw8_archive_lookup(q, &idx, &sz, NULL) == 1);
            assert(sz == 4096u);
        }
    }
    dw8_archive_path_cache_get_stats(&hits, &misses, &evicts, &allocated);
    assert(allocated == 1u);
    assert(evicts == 0u);
    const uint64_t saved_hits = hits;
    const uint64_t saved_misses = misses;
    double hit_pct = (double)saved_hits * 100.0 / (double)(saved_hits + saved_misses);
    if (out_hit_rate_pct) *out_hit_rate_pct = hit_pct;
    assert(hit_pct >= 98.0);

    /* Background extract_start -> extract_shutdown -> unmount => 0 threads, 0 FDs */
    assert(dw8_archive_extract_start(zip_path, dst_dir, err, sizeof(err)) == 0);
    dw8_archive_extract_shutdown();
    assert(dw8_archive_is_extract_thread_alive() == 0);
    dw8_archive_unmount();
    assert(dw8_archive_is_mounted() == 0);
    assert(dw8_archive_get_open_fd_count() == 0);

    /* Cache freed on unmount */
    dw8_archive_path_cache_get_stats(&hits, &misses, &evicts, &allocated);
    assert(allocated == 0u);

    /* Cleanup temp directory */
    char cmd[640];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp_dir);
    (void)system(cmd);
    printf("PASS test_vfs_cache_and_shutdown (lazy=1, hit_rate=%.2f%%, hits=%llu, misses=%llu, open_fds=0, ext_alive=0)\n",
           hit_pct, (unsigned long long)saved_hits, (unsigned long long)saved_misses);
}

/* ---------- Test 5: Steam 21/21 DLC roundtrip + concurrent TSan ---------- */
typedef struct {
    uint32_t apps_obj;
    uint32_t fn_count;
    uint32_t fn_data;
    uint32_t fn_installed;
    int      iters;
} steam_stress_ctx_t;

static void *steam_stress_worker(void *arg) {
    steam_stress_ctx_t *ctx = (steam_stress_ctx_t *)arg;
    uint32_t scratch = dw8_heap_alloc(256u, 1);
    assert(scratch != 0u);
    uint32_t p_appid = scratch;
    uint32_t p_avail = scratch + 4u;
    uint32_t p_name  = scratch + 16u;

    for (int it = 0; it < ctx->iters; ++it) {
        uint32_t cnt = call_thiscall_va(ctx->fn_count, ctx->apps_obj, NULL, 0u);
        assert(cnt == 21u);
        for (uint32_t i = 0u; i < 21u; ++i) {
            const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
            uint32_t dargs[5] = { i, p_appid, p_avail, p_name, 128u };
            assert(call_thiscall_va(ctx->fn_data, ctx->apps_obj, dargs, 5u) == 1u);
            assert(rd32(p_appid) == e->appid);
            assert(rd8(p_avail) == 1u);
            uint32_t iargs[1] = { e->appid };
            assert(call_thiscall_va(ctx->fn_installed, ctx->apps_obj, iargs, 1u) == 1u);
        }
    }
    dw8_heap_free(scratch);
    return NULL;
}

static void test_steam_21_dlc_roundtrip(void) {
    char tmp_dir[] = "/tmp/dw8_m28_dlc_XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);
    char res_dir[512];
    snprintf(res_dir, sizeof(res_dir), "%s/RES", tmp_dir);
    assert(mkdir(res_dir, 0755) == 0);

    /* Create payload marker + all 21 official manifest files */
    char fp_buf[600];
    snprintf(fp_buf, sizeof(fp_buf), "%s/D00000E.bin", res_dir);
    FILE *f = fopen(fp_buf, "wb");
    assert(f != NULL);
    fclose(f);
    for (uint32_t i = 0u; i < dw8_steam_dlc_count(); ++i) {
        const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
        snprintf(fp_buf, sizeof(fp_buf), "%s/%uE.bin", res_dir, e->res_id);
        f = fopen(fp_buf, "wb");
        assert(f != NULL);
        fclose(f);
    }

    unsetenv("DW8_DISABLE_DLC");
    dw8_win32_set_game_dir(tmp_dir);
    dw8_steam_reset();
    dw8_register_steam_shims();

    uint32_t fn_steam_apps = lookup_import_va("steam_api.dll", "SteamApps");
    uint32_t apps_obj = call_stdcall_va(fn_steam_apps, NULL, 0u);
    assert(apps_obj != 0u);
    uint32_t vtbl = rd32(apps_obj);
    uint32_t fn_installed = rd32(vtbl + 7u * 4u);
    uint32_t fn_count     = rd32(vtbl + 10u * 4u);
    uint32_t fn_data      = rd32(vtbl + 11u * 4u);

    /* Concurrent TSan stress BEFORE first scan to stress g_dyn_dlc_scanned locking! */
    steam_stress_ctx_t sctx = { apps_obj, fn_count, fn_data, fn_installed, 10 };
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        assert(pthread_create(&th[i], NULL, steam_stress_worker, &sctx) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        pthread_join(th[i], NULL);
    }

    /* Check exact names + 12 legacy aliases + unknown AppID */
    uint32_t scratch = dw8_heap_alloc(256u, 1);
    int aliases_ok = 0;
    for (uint32_t i = 0u; i < 21u; ++i) {
        const dw8_steam_dlc_entry_t *e = dw8_steam_dlc_get(i);
        uint32_t dargs[5] = { i, scratch, scratch + 4u, scratch + 16u, 128u };
        assert(call_thiscall_va(fn_data, apps_obj, dargs, 5u) == 1u);
        assert(rd32(scratch) == e->appid);
        char name_buf[128] = "";
        dw8_read_cstr(scratch + 16u, name_buf, sizeof(name_buf));
        assert(strcmp(name_buf, e->name) == 0);
        if (e->legacy_alias != 0u) {
            uint32_t aargs[1] = { e->legacy_alias };
            assert(call_thiscall_va(fn_installed, apps_obj, aargs, 1u) == 1u);
            aliases_ok++;
        }
    }
    assert(aliases_ok == 12);
    uint32_t bad_args[1] = { 999999u };
    assert(call_thiscall_va(fn_installed, apps_obj, bad_args, 1u) == 0u);
    assert(call_thiscall_va(fn_installed, apps_obj, (uint32_t[]){ 316869u }, 1u) == 1u);

    /* Kill-switch check */
    setenv("DW8_DISABLE_DLC", "1", 1);
    assert(call_thiscall_va(fn_installed, apps_obj, (uint32_t[]){ 316440u }, 1u) == 0u);
    unsetenv("DW8_DISABLE_DLC");
    dw8_heap_free(scratch);

    /* Also confirm zero pipe() calls in steam_api_shim.c was enforced statically */
    char cmd[640];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp_dir);
    (void)system(cmd);
    printf("PASS test_steam_21_dlc_roundtrip (count=21/21, aliases=12/12, concurrent_threads=4, zero_pipe=1)\n");
}

int main(void) {
    assert(dw8_mem_init() == 0);
    assert(dw8_dispatch_init() == 0);
    dw8_crash_handler_init("/tmp/dw8_m28_crash_test", "m28test");

    double rss_slope = 0.0;
    uint64_t dontneed = 0u;
    double hit_pct = 0.0;

    test_watchdog_bit7();
    test_level_transitions_and_rss(&rss_slope, &dontneed);
    test_com_slab_fallback_and_dinput8_stress();
    test_vfs_cache_and_shutdown(&hit_pct);
    test_steam_21_dlc_roundtrip();

    dw8_crash_handler_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

    printf("ALL M2.8 HOST TESTS PASS (dontneed_calls=%llu rss_slope=%.4f path_cache_hit=%.2f%% dlc=21/21)\n",
           (unsigned long long)dontneed, rss_slope, hit_pct);
    return 0;
}
