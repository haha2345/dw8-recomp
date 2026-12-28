/*
 * tests/host_determinism_test.c
 *
 * Phase C M3.3 (WP-C2 / RT-C05 / RT-C08) verification suite & CLI comparator:
 *   1. 6-clock virtualization (timeGetTime, QPC/QPF, GetTickCount,
 *      GetSystemTimeAsFileTime, GetLocalTime, dshow_now_ns):
 *        - Monotonicity & exact floor(frame_idx * 1e9 / 60) cadence
 *        - UTC wall-clock anchor 2026-01-01T12:00:00.000Z (timezone-immune)
 *        - Bounded _Thread_local sub-tick (+100 ns/query, capped at 1.5 ms)
 *        - Multi-thread isolation (worker pthreads cannot pollute main thread)
 *   2. FAudio synchronous 800-sample/frame pump at Present:
 *        - Background async callback worker disabled (0 callbacks during real usleep)
 *        - Exact deterministic frame delivery for OnBufferEnd & OnStreamEnd across dual runs
 *   3. Telemetry 250ms poller & dynamic governor tier freeze + VCOMP serial default
 *   4. SplitMix32 RNG seeding (0x00AAF1B4 + per-thread [ptd+0x14]) & strict
 *      .rdata [0x009D3000, 0x00A49C00) write-rejection guard (0x00A21654 / 0x00A217D8)
 *   5. Per-frame fnv1a64 JSONL trace & O(N) divergence detector:
 *        - 600-frame dual-run -> 0 divergences (first_divergent_frame == -1)
 *        - Double-blind fault injection at frame 500 (runtime DW8_DET_INJECT_PERTURB_FRAME=500
 *          AND 1-bit JSONL mutation at frame 500) -> exact first_divergent_frame == 500!
 *
 * CLI comparator mode:
 *   ./host_determinism_test --compare <trace_a.jsonl> <trace_b.jsonl> [--expect-first-div N]
 */
#define _GNU_SOURCE

#if !defined(DW8_TEST_AUTOMATION) || !DW8_TEST_AUTOMATION
#error "host_determinism_test.c requires -DDW8_TEST_AUTOMATION=1"
#endif

#include "../host_pc/dw8_det_runtime.h"
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/mem.h"
#include "../runtime/sched/dw8_telemetry.h"
#include "../runtime/win32/win32_common.h"
#ifdef DW8_ENABLE_FAUDIO
#include "../runtime/audio/faudio_backend.h"
#endif

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Empty lifted function table for standalone linking without libdw8_lifted.a */
const dw8_func_entry_t g_dw8_lifted_funcs[1] = { { 0u, NULL } };
const uint32_t         g_dw8_lifted_count    = 0u;

extern uint64_t dw8_dshow_query_now_ns_for_test(void);
#ifdef DW8_ENABLE_FAUDIO
extern void dw8_faudio_det_pump_frame(uint32_t samples);
extern void dw8_faudio_det_get_stats(uint64_t *out_samples, uint64_t *out_quanta, uint64_t *out_callbacks);
#endif

static int g_checks_passed = 0;
static int g_checks_failed = 0;

#define CHECK(cond, fmt, ...)                                                        \
    do {                                                                             \
        if (cond) {                                                                  \
            g_checks_passed++;                                                       \
        } else {                                                                     \
            g_checks_failed++;                                                       \
            fprintf(stderr, "[FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__,           \
                    ##__VA_ARGS__);                                                  \
        }                                                                            \
    } while (0)

/* ---- Helper to invoke resolved Win32 stdcall import thunks on a guest CPU ---- */

static uint32_t call_stdcall_0(CPU *c, uint32_t thunk_va) {
    uint32_t saved_esp = c->esp;
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk_va);
    c->esp = saved_esp;
    return c->eax;
}

static uint32_t call_stdcall_1(CPU *c, uint32_t thunk_va, uint32_t arg0) {
    uint32_t saved_esp = c->esp;
    push32(c, arg0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk_va);
    c->esp = saved_esp;
    return c->eax;
}

/* ---- Test 1: 6-Clock Monotonicity, Sub-Tick Cap & Multi-Thread Isolation ---- */

typedef struct {
    volatile int go;
    uint64_t     first_ns;
    uint64_t     last_ns;
    int          monotonic_ok;
} clock_worker_arg_t;

static void *clock_hammer_worker(void *arg) {
    DW8_X28_ENTER_HOST();
    dw8_x28_ensure_base();
    clock_worker_arg_t *w = (clock_worker_arg_t *)arg;
    while (!__atomic_load_n(&w->go, __ATOMIC_ACQUIRE)) {
        /* spin until synchronized start */
    }
    uint64_t prev = 0ULL;
    w->monotonic_ok = 1;
    for (uint32_t i = 0u; i < 25000u; ++i) {
        uint64_t cur = (i & 1u) ? dw8_det_clock_ns() : dw8_dshow_query_now_ns_for_test();
        if (i == 0u) {
            w->first_ns = cur;
        } else if (cur < prev) {
            w->monotonic_ok = 0;
        }
        prev = cur;
    }
    w->last_ns = prev;
    /* Worker Sleep(5) must also remain strictly thread-local without polluting main thread */
    dw8_det_sleep_ms(5u);
    DW8_X28_EXIT_HOST();
    return NULL;
}

static void test_six_clocks_and_tls_isolation(CPU *cpu, uint32_t scratch_va) {
    fprintf(stderr, "=== [1/5] Testing 6 virtualized clocks & TLS sub-tick isolation ===\n");

    /* Force non-UTC host timezone to prove GetLocalTime is 100% TZ-immune */
    setenv("TZ", "America/Los_Angeles", 1);
    tzset();

    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled  = 1;
    cfg.rng_seed = DW8_DET_DEFAULT_RNG_SEED;
    CHECK(dw8_det_init(&cfg) == 0, "dw8_det_init succeeded");
    CHECK(dw8_det_is_enabled() == 1, "dw8_det_is_enabled() == 1");
    CHECK(dw8_det_get_frame_idx() == 0ULL, "initial frame_idx == 0");

    uint32_t fn_tgt = 0, fn_qpf = 0, fn_qpc = 0, fn_gtc = 0, fn_ft = 0, fn_lt = 0, fn_slp = 0, fn_pid = 0;
    CHECK(dw8_resolve_import("WINMM.dll",    "timeGetTime",              &fn_tgt) && fn_tgt != 0, "resolved timeGetTime");
    CHECK(dw8_resolve_import("KERNEL32.dll", "QueryPerformanceFrequency",&fn_qpf) && fn_qpf != 0, "resolved QPF");
    CHECK(dw8_resolve_import("KERNEL32.dll", "QueryPerformanceCounter",  &fn_qpc) && fn_qpc != 0, "resolved QPC");
    CHECK(dw8_resolve_import("KERNEL32.dll", "GetTickCount",             &fn_gtc) && fn_gtc != 0, "resolved GetTickCount");
    CHECK(dw8_resolve_import("KERNEL32.dll", "GetSystemTimeAsFileTime",  &fn_ft)  && fn_ft  != 0, "resolved GetSystemTimeAsFileTime");
    CHECK(dw8_resolve_import("KERNEL32.dll", "GetLocalTime",             &fn_lt)  && fn_lt  != 0, "resolved GetLocalTime");
    CHECK(dw8_resolve_import("KERNEL32.dll", "Sleep",                    &fn_slp) && fn_slp != 0, "resolved Sleep");
    CHECK(dw8_resolve_import("KERNEL32.dll", "GetCurrentProcessId",      &fn_pid) && fn_pid != 0, "resolved GetCurrentProcessId");

    CHECK(call_stdcall_0(cpu, fn_pid) == DW8_DET_FIXED_PID, "GetCurrentProcessId pinned to %u", DW8_DET_FIXED_PID);

    /* QPF == 1 GHz */
    (void)call_stdcall_1(cpu, fn_qpf, scratch_va);
    CHECK(rd64(scratch_va) == 1000000000ULL, "QPF == 1 GHz (got %" PRIu64 ")", rd64(scratch_va));

    /* First query on frame 0 -> 0 ns, followed by +100 ns per intra-frame query */
    (void)call_stdcall_1(cpu, fn_qpc, scratch_va);
    uint64_t qpc0 = rd64(scratch_va);
    (void)call_stdcall_1(cpu, fn_qpc, scratch_va);
    uint64_t qpc1 = rd64(scratch_va);
    uint64_t dshow2 = dw8_dshow_query_now_ns_for_test();
    CHECK(qpc0 == 0ULL,   "frame 0 query #0 QPC == 0 ns (got %" PRIu64 ")", qpc0);
    CHECK(qpc1 == 100ULL, "frame 0 query #1 QPC == 100 ns (got %" PRIu64 ")", qpc1);
    CHECK(dshow2 == 200ULL, "frame 0 query #2 dshow_now_ns == 200 ns (got %" PRIu64 ")", dshow2);

    /* Wall-clock anchor check: 2026-01-01T12:00:00.000Z (Thursday, wday=4) */
    (void)call_stdcall_1(cpu, fn_lt, scratch_va + 32u);
    CHECK(rd16(scratch_va + 32u + 0u)  == 2026u, "GetLocalTime year == 2026");
    CHECK(rd16(scratch_va + 32u + 2u)  == 1u,    "GetLocalTime month == 1");
    CHECK(rd16(scratch_va + 32u + 4u)  == 4u,    "GetLocalTime wday == 4 (Thu)");
    CHECK(rd16(scratch_va + 32u + 6u)  == 1u,    "GetLocalTime mday == 1");
    CHECK(rd16(scratch_va + 32u + 8u)  == 12u,   "GetLocalTime hour == 12 (UTC)");
    CHECK(rd16(scratch_va + 32u + 10u) == 0u,    "GetLocalTime min == 0");
    CHECK(rd16(scratch_va + 32u + 12u) == 0u,    "GetLocalTime sec == 0");

    (void)call_stdcall_1(cpu, fn_ft, scratch_va + 64u);
    uint64_t ft_val = rd64(scratch_va + 64u);
    uint64_t expected_ft_base = (1767268800ULL + 11644473600ULL) * 10000000ULL;
    uint64_t expected_ft_q4   = expected_ft_base + (uint64_t)4u;
    CHECK(ft_val == expected_ft_q4, /* query #4 -> +400 ns = +4 FILETIME ticks */
          "GetSystemTimeAsFileTime exact 100ns tick (got %" PRIu64 " want %" PRIu64 ")",
          ft_val, expected_ft_q4);

    /* Multi-thread isolation: 4 workers hammer virtual clocks 25,000 times each */
    dw8_det_reset();
    (void)call_stdcall_1(cpu, fn_qpc, scratch_va);
    CHECK(rd64(scratch_va) == 0ULL, "post-reset main QPC == 0");

    pthread_t th[4];
    clock_worker_arg_t warg[4];
    memset(warg, 0, sizeof(warg));
    for (int i = 0; i < 4; ++i) {
        CHECK(pthread_create(&th[i], NULL, clock_hammer_worker, &warg[i]) == 0,
              "spawned clock worker %d", i);
    }
    for (int i = 0; i < 4; ++i) {
        __atomic_store_n(&warg[i].go, 1, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < 4; ++i) {
        pthread_join(th[i], NULL);
        CHECK(warg[i].monotonic_ok == 1, "worker %d monotonic", i);
        CHECK(warg[i].first_ns == 0ULL, "worker %d started at 0 ns", i);
        CHECK(warg[i].last_ns == DW8_DET_SUBTICK_MAX_NS,
              "worker %d capped at 1.5 ms (got %" PRIu64 ")", i, warg[i].last_ns);
    }

    /* Main thread's sub-tick must still be at query #1 (+100 ns), completely untouched by workers! */
    (void)call_stdcall_1(cpu, fn_qpc, scratch_va);
    CHECK(rd64(scratch_va) == 100ULL,
          "main thread sub-tick unpolluted by 100,000 worker queries (got %" PRIu64 ")",
          rd64(scratch_va));
    CHECK(dw8_det_get_frame_idx() == 0ULL, "frame_idx still 0 after worker queries");

    /* Intra-frame polling anti-deadlock & 1.5 ms cap check on main thread */
    uint32_t ms_start = call_stdcall_0(cpu, fn_tgt);
    CHECK(ms_start == 0u, "timeGetTime starts at 0 ms");
    for (int i = 0; i < 10500; ++i) {
        (void)call_stdcall_0(cpu, fn_gtc);
    }
    uint32_t ms_mid = call_stdcall_0(cpu, fn_tgt);
    CHECK(ms_mid == 1u, "intra-frame polling reached +1 ms (no spin deadlock, got %u)", ms_mid);
    for (int i = 0; i < 10000; ++i) {
        (void)call_stdcall_0(cpu, fn_gtc);
    }
    (void)call_stdcall_1(cpu, fn_qpc, scratch_va);
    CHECK(rd64(scratch_va) == DW8_DET_SUBTICK_MAX_NS,
          "main thread intra-frame sub-tick capped strictly at 1,500,000 ns (got %" PRIu64 ")",
          rd64(scratch_va));

    /* KTGL L_005C90A0 pre-Present 16ms frame-pacer Sleep(15) check:
     * Sleep(15) advances thread-local sleep offset so 16ms frame limiters never deadlock,
     * and snaps back to exact floor(frame_idx * 1e9 / 60) once Present catches up! */
    (void)call_stdcall_1(cpu, fn_slp, 15u);
    CHECK(call_stdcall_0(cpu, fn_tgt) == 16u,
          "pre-Present Sleep(15) reaches 16 ms deadline cleanly");

    /* Frame advancement cadence across 60 frames: exact floor(frame_idx * 1e9 / 60) */
    uint64_t prev_ns = 16500000ULL;
    for (uint64_t f = 1ULL; f <= 60ULL; ++f) {
        uint64_t got_f = dw8_det_advance_frame();
        uint64_t qns   = dw8_det_qpc_ticks();
        uint64_t want  = (f * 1000000000ULL) / 60ULL;
        if (f == 1ULL || f == 2ULL || f == 3ULL || f == 60ULL) {
            CHECK(got_f == f && qns == want && qns > prev_ns,
                  "frame %" PRIu64 " QPC == %" PRIu64 " (want %" PRIu64 ")", f, qns, want);
        } else if (!(got_f == f && qns == want && qns > prev_ns)) {
            CHECK(0, "frame %" PRIu64 " clock mismatch", f);
        }
        prev_ns = qns;
    }
    (void)call_stdcall_0(cpu, fn_tgt);
    CHECK(call_stdcall_0(cpu, fn_gtc) == 1000u, "frame 60 GetTickCount == 1000 ms");
    (void)call_stdcall_1(cpu, fn_lt, scratch_va + 32u);
    CHECK(rd16(scratch_va + 32u + 12u) == 1u, "frame 60 GetLocalTime wSecond == 1");
}

/* ---- Test 2: FAudio Synchronous 800-Sample Callback Determinism ---- */

#ifdef DW8_ENABLE_FAUDIO
typedef struct {
    uint32_t buf_end_count;
    uint32_t stream_end_count;
    uint64_t buf_end_frames[8];
    uint32_t buf_end_ctxs[8];
    uint64_t stream_end_frame;
} faudio_det_log_t;

static faudio_det_log_t g_fa_log;

static void test_xa2_cb_noop_0(CPU *c)   { DW8_RET_STDCALL_VOID(c, 1); }
static void test_xa2_cb_noop_1(CPU *c)   { DW8_RET_STDCALL_VOID(c, 2); }
static void test_xa2_cb_noop_2(CPU *c)   { DW8_RET_STDCALL_VOID(c, 3); }

static void test_xa2_on_stream_end(CPU *c) {
    g_fa_log.stream_end_count++;
    g_fa_log.stream_end_frame = dw8_det_get_frame_idx();
    DW8_RET_STDCALL_VOID(c, 1);
}

static void test_xa2_on_buffer_end(CPU *c) {
    uint32_t ctx_va = DW8_ARG(c, 1);
    uint32_t idx = g_fa_log.buf_end_count++;
    if (idx < 8u) {
        g_fa_log.buf_end_frames[idx] = dw8_det_get_frame_idx();
        g_fa_log.buf_end_ctxs[idx]   = ctx_va;
    }
    DW8_RET_STDCALL_VOID(c, 2);
}

static void run_single_faudio_det_pass(uint32_t base_va, faudio_det_log_t *out_log) {
    setenv("SDL_AUDIODRIVER", "dummy", 1);

    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled  = 1;
    cfg.rng_seed = 0xC0DEC0DEu;
    CHECK(dw8_det_init(&cfg) == 0, "FAudio det_init ok");
    memset(&g_fa_log, 0, sizeof(g_fa_log));

    static const dw8_shim_fn cb_fns[7] = {
        test_xa2_cb_noop_1,     /* 0 OnVoiceProcessingPassStart(this, bytes) */
        test_xa2_cb_noop_0,     /* 1 OnVoiceProcessingPassEnd(this) */
        test_xa2_on_stream_end, /* 2 OnStreamEnd(this) */
        test_xa2_cb_noop_1,     /* 3 OnBufferStart(this, ctx) */
        test_xa2_on_buffer_end, /* 4 OnBufferEnd(this, ctx) */
        test_xa2_cb_noop_1,     /* 5 OnLoopEnd(this, ctx) */
        test_xa2_cb_noop_2      /* 6 OnVoiceError(this, ctx, hr) */
    };
    uint32_t cb_vtbl = dw8_com_build_vtable("IXAudio2VoiceCallback_DetTest", NULL, cb_fns, 7);
    uint32_t cb_obj  = base_va + 0x000u;
    wr32(cb_obj, cb_vtbl);

    uint32_t eng_obj = dw8_com_alloc(16u);
    uint32_t mv_obj  = dw8_com_alloc(16u);
    uint32_t sv_obj  = dw8_com_alloc(16u);

    CHECK(dw8_faudio_engine_create(eng_obj) == 0, "faudio_engine_create");
    CHECK(dw8_faudio_engine_initialize(eng_obj, 0u, 1u) == 0u, "faudio_engine_initialize");
    CHECK(dw8_faudio_engine_create_mastering_voice(eng_obj, mv_obj, 2u, 48000u, 0u, 0u, 0u) == 0u,
          "faudio_create_mastering_voice");

    /* WAVEFORMATEX: PCM 16-bit stereo @ 48000 Hz (4 bytes/sample frame) */
    uint32_t wfx_va = base_va + 0x100u;
    memset(DW8_PTR(wfx_va), 0, 32u);
    wr16(wfx_va + 0u,  1u);        /* WAVE_FORMAT_PCM */
    wr16(wfx_va + 2u,  2u);        /* nChannels = 2 */
    wr32(wfx_va + 4u,  48000u);    /* nSamplesPerSec = 48000 */
    wr32(wfx_va + 8u,  192000u);   /* nAvgBytesPerSec */
    wr16(wfx_va + 12u, 4u);        /* nBlockAlign = 4 */
    wr16(wfx_va + 14u, 16u);       /* wBitsPerSample = 16 */
    wr16(wfx_va + 16u, 0u);        /* cbSize = 0 */

    CHECK(dw8_faudio_engine_create_source_voice(eng_obj, sv_obj, wfx_va, 0u, 2.0f, cb_obj, 0u, 0u) == 0u,
          "faudio_create_source_voice");

    /* Submit Buffer #1: 1600 stereo frames (6400 B = exact 2 Present frames @ 800 samples/frame)
     * Submit Buffer #2:  800 stereo frames (3200 B = exact 1 Present frame, END_OF_STREAM=0x40) */
    uint32_t pcm1_va = base_va + 0x1000u;
    uint32_t pcm2_va = base_va + 0x3000u;
    memset(DW8_PTR(pcm1_va), 0, 6400u);
    memset(DW8_PTR(pcm2_va), 0, 3200u);

    uint32_t xb1_va = base_va + 0x200u;
    memset(DW8_PTR(xb1_va), 0, 36u);
    wr32(xb1_va + 0u,  0u);        /* Flags = 0 */
    wr32(xb1_va + 4u,  6400u);     /* AudioBytes = 1600 * 4 */
    wr32(xb1_va + 8u,  pcm1_va);
    wr32(xb1_va + 32u, 0x1111u);   /* pContext */

    uint32_t xb2_va = base_va + 0x240u;
    memset(DW8_PTR(xb2_va), 0, 36u);
    wr32(xb2_va + 0u,  0x0040u);   /* FAUDIO_END_OF_STREAM */
    wr32(xb2_va + 4u,  3200u);     /* AudioBytes = 800 * 4 */
    wr32(xb2_va + 8u,  pcm2_va);
    wr32(xb2_va + 32u, 0x2222u);   /* pContext */

    CHECK(dw8_faudio_source_submit_buffer(sv_obj, xb1_va, 0u) == 0u, "submit buf 1");
    CHECK(dw8_faudio_source_submit_buffer(sv_obj, xb2_va, 0u) == 0u, "submit buf 2");
    CHECK(dw8_faudio_source_start(sv_obj, 0u, 0u) == 0u, "source start");

    /* Sleep 35 ms real wall time WITHOUT calling Present -> MUST fire ZERO async callbacks! */
    usleep(35000);
    uint64_t pumped_s = 0, pumped_q = 0, cbs = 0;
    dw8_faudio_det_get_stats(&pumped_s, &pumped_q, &cbs);
    CHECK(g_fa_log.buf_end_count == 0u && g_fa_log.stream_end_count == 0u && pumped_s == 0ULL,
          "0 async FAudio blocks/callbacks fired during 35ms real sleep (buf_end=%u pumped=%" PRIu64 ")",
          g_fa_log.buf_end_count, pumped_s);

    /* Pump 5 frames synchronously (800 samples/frame, matching dev_Present order) */
    for (uint32_t f = 1u; f <= 5u; ++f) {
        dw8_faudio_det_pump_frame(DW8_DET_FAUDIO_SAMPLES_PER_FRAME);
        (void)dw8_det_advance_frame();
    }

    dw8_faudio_det_get_stats(&pumped_s, &pumped_q, &cbs);
    CHECK(pumped_s == 4000ULL && pumped_q == 5ULL,
          "5 frames pumped exact 4000 samples / 5 quanta (got %" PRIu64 " / %" PRIu64 ")",
          pumped_s, pumped_q);
    /* Note: frame_idx increments right AFTER dw8_faudio_det_pump_frame in dev_Present.
     * FAudio's XAudio2 resampler holds a buffer across its boundary sample until the start
     * of the next 800-sample quantum (overlap padding flush), so 1600-sample buf #1 (2 quanta)
     * retires on quantum #3 (pre-inc frame_idx=2), and 800-sample buf #2 (1 quantum + EOS)
     * retires + fires OnStreamEnd exact 1 quantum later on quantum #4 (pre-inc frame_idx=3)! */
    CHECK(g_fa_log.buf_end_count == 2u, "exact 2 OnBufferEnd callbacks fired (got %u)", g_fa_log.buf_end_count);
    CHECK(g_fa_log.stream_end_count == 1u, "exact 1 OnStreamEnd callback fired (got %u)", g_fa_log.stream_end_count);
    CHECK(g_fa_log.buf_end_ctxs[0] == 0x1111u && g_fa_log.buf_end_frames[0] == 2ULL,
          "buf #1 OnBufferEnd at exact quantum #3 (pre-inc frame_idx=2, got %" PRIu64 ")",
          g_fa_log.buf_end_frames[0]);
    CHECK(g_fa_log.buf_end_ctxs[1] == 0x2222u && g_fa_log.buf_end_frames[1] == 3ULL,
          "buf #2 OnBufferEnd exact +1 quantum later at quantum #4 (pre-inc frame_idx=3, got %" PRIu64 ")",
          g_fa_log.buf_end_frames[1]);
    CHECK(g_fa_log.stream_end_frame == 3ULL,
          "OnStreamEnd at exact quantum #4 (pre-inc frame_idx=3, got %" PRIu64 ")",
          g_fa_log.stream_end_frame);

    *out_log = g_fa_log;
    dw8_faudio_shutdown();
}

static void test_faudio_sync_800_determinism(uint32_t base_va) {
    fprintf(stderr, "=== [2/5] Testing FAudio Present 800-sample synchronous drain ===\n");
    faudio_det_log_t run1, run2;
    run_single_faudio_det_pass(base_va, &run1);
    run_single_faudio_det_pass(base_va, &run2);
    CHECK(memcmp(&run1, &run2, sizeof(run1)) == 0,
          "FAudio dual-run callback sequence & frame indices 100%% bit-identical");
}
#else
static void test_faudio_sync_800_determinism(uint32_t base_va) {
    (void)base_va;
    fprintf(stderr, "=== [2/5] FAudio disabled in this build; skipping FAudio subtest ===\n");
}
#endif

/* ---- Test 3: Telemetry 250ms Freeze & VCOMP Serial Default ---- */

static int g_gov_cb_fires = 0;
static void test_gov_cb(const dw8_governor_action_t *act,
                        const dw8_telemetry_snapshot_t *snap,
                        void *user) {
    (void)act; (void)snap; (void)user;
    g_gov_cb_fires++;
}

static void test_telemetry_freeze_and_vcomp_serial(void) {
    fprintf(stderr, "=== [3/5] Testing telemetry 250ms tier freeze & VCOMP serial default ===\n");

    unsetenv("DW8_DET_VCOMP_SERIAL");
    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled  = 1;
    cfg.rng_seed = DW8_DET_DEFAULT_RNG_SEED;
    CHECK(dw8_det_init(&cfg) == 0, "det_init default vcomp_serial");
    CHECK(dw8_det_vcomp_serial_enabled() == 1, "DW8_DET_VCOMP_SERIAL defaults to 1 under DW8_DETERMINISTIC=1");

    setenv("DW8_DET_VCOMP_SERIAL", "0", 1);
    CHECK(dw8_det_init(&cfg) == 0, "det_init explicit vcomp_serial=0");
    CHECK(dw8_det_vcomp_serial_enabled() == 0, "DW8_DET_VCOMP_SERIAL=0 override honored for S3b");
    unsetenv("DW8_DET_VCOMP_SERIAL");
    CHECK(dw8_det_init(&cfg) == 0, "det_init restored vcomp_serial=1");

    /* Telemetry freeze: critical 45.0 C battery push must NOT trigger tier switch or poller callbacks */
    g_gov_cb_fires = 0;
    dw8_telemetry_init();
    dw8_telemetry_register_governor_cb(test_gov_cb, NULL);
    CHECK(dw8_telemetry_start_poller(200u) == 0, "dw8_telemetry_start_poller frozen cleanly");
    dw8_telemetry_push_android_battery(450 /* 45.0 C >= 35.8 C CRITICAL */, 0, 0);
    dw8_telemetry_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    CHECK(dw8_telemetry_poll_once(&snap) == 0, "dw8_telemetry_poll_once under freeze");
    usleep(30000);
    dw8_governor_action_t gov;
    dw8_telemetry_get_governor_state(&gov);
    CHECK(gov.level == DW8_THERM_LEVEL_NORMAL && gov.enable_drs_sgsr == 0 && g_gov_cb_fires == 0,
          "governor locked to initial NORMAL tier (level=%d drs=%d cb_fires=%d)",
          (int)gov.level, gov.enable_drs_sgsr, g_gov_cb_fires);
    dw8_telemetry_shutdown();
}

/* ---- Test 4: SplitMix32 RNG Seeding, [ptd+0x14], and .rdata Protection ---- */

static void test_rng_seeding_and_rdata_guard(CPU *cpu, uint32_t tib_va) {
    fprintf(stderr, "=== [4/5] Testing SplitMix32 RNG seeding, [ptd+0x14] & .rdata guard ===\n");

    /* Commit synthetic PE .rdata [0x009D3000, 0x00A49C00) and .data [0x00A4A000, 0x00AC0000) */
    CHECK(dw8_mem_commit(DW8_DET_PE_RDATA_BEGIN, DW8_DET_PE_RDATA_END - DW8_DET_PE_RDATA_BEGIN, DW8_PROT_RW) == 0,
          "committed .rdata test window");
    CHECK(dw8_mem_commit(DW8_DET_PE_DATA_BEGIN, 0x00080000u, DW8_PROT_RW) == 0,
          "committed .data test window");

    /* Populate canonical Launch.exe .rdata FP constants at 0x00A21654 (2^32f) & 0x00A217D8 (pi/180) */
    const uint32_t kConst2Pow32Bits = 0x4F800000u; /* 4294967296.0f */
    const uint64_t kConstDegRadBits = 0x3F91DF46A0000000ULL;
    wr32(0x00A21654u, kConst2Pow32Bits);
    wr64(0x00A217D8u, kConstDegRadBits);

    /* Fault injection: attempt to seed .rdata addresses MUST be rejected (-1) with 0 mutation! */
    CHECK(dw8_det_is_writable_guest_rng_va(0x00A21654u) == 0, ".rdata 0x00A21654 rejected");
    CHECK(dw8_det_is_writable_guest_rng_va(0x00A217D8u) == 0, ".rdata 0x00A217D8 rejected");
    CHECK(dw8_det_write_guest_rng_slot(0x00A21654u, 0xDEADBEEFu) == -1, "write to 0x00A21654 blocked");
    CHECK(dw8_det_write_guest_rng_slot(0x00A217D8u, 0xCAFEBABEu) == -1, "write to 0x00A217D8 blocked");
    CHECK(rd32(0x00A21654u) == kConst2Pow32Bits && rd64(0x00A217D8u) == kConstDegRadBits,
          ".rdata math constants 100%% preserved");

    /* Set up simulated MSVC CRT __flsindex (slot 3) & heap _tiddata (ptd) for main thread */
    uint32_t ptd_va = dw8_heap_alloc(0x214u, 1);
    CHECK(ptd_va >= DW8_HEAP_BASE, "allocated guest CRT _tiddata at 0x%08X", ptd_va);
    wr32(DW8_DET_CRT_FLS_IDX_VA, 3u);
    wr32(tib_va + 0x100u + 3u * 4u, ptd_va);
    wr32(ptd_va + 0x00u, 0u);  /* _tid == 0 during _getptd_noexit before GetCurrentThreadId */
    wr32(ptd_va + 0x14u, 1u);  /* _holdrand == 1 from _initptd */

    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled  = 1;
    cfg.rng_seed = 0xC0DEC0DEu;
    CHECK(dw8_det_init(&cfg) == 0, "det_init seed 0xC0DEC0DE");

    /* Trigger lazy PTD seeding via real KERNEL32!GetCurrentThreadId shim */
    uint32_t fn_gtid = 0;
    CHECK(dw8_resolve_import("KERNEL32.dll", "GetCurrentThreadId", &fn_gtid) && fn_gtid != 0,
          "resolved GetCurrentThreadId");
    uint32_t tid = call_stdcall_0(cpu, fn_gtid);
    uint32_t seeded_ptd_holdrand = rd32(ptd_va + 0x14u);
    CHECK(seeded_ptd_holdrand != 1u && seeded_ptd_holdrand != 0u,
          "GetCurrentThreadId seeded lazy [ptd+0x14] = 0x%08X (tid=%u)", seeded_ptd_holdrand, tid);
    wr32(ptd_va + 0x00u, tid); /* complete _getptd_noexit _tid assignment */

    /* Mutate [ptd+0x14] & 0x00AAF1B4, then verify dw8_det_seed_guest_rng / dw8_det_reset restores exact seeds */
    wr32(DW8_DET_RNG_MAIN_VA, 0u);
    wr32(ptd_va + 0x14u, 0x1234u);
    dw8_det_seed_guest_rng();

    uint32_t sm = 0xC0DEC0DEu;
    uint32_t expected_main = dw8_det_splitmix32(&sm);
    CHECK(rd32(DW8_DET_RNG_MAIN_VA) == expected_main,
          "0x00AAF1B4 seeded to SplitMix32(0xC0DEC0DE)=0x%08X (got 0x%08X)",
          expected_main, rd32(DW8_DET_RNG_MAIN_VA));
    CHECK(rd32(ptd_va + 0x14u) == seeded_ptd_holdrand,
          "dw8_det_seed_guest_rng restored exact [ptd+0x14]=0x%08X", rd32(ptd_va + 0x14u));

    /* Different seed produces distinct deterministic state */
    cfg.rng_seed = 0x1337BEEFu;
    CHECK(dw8_det_init(&cfg) == 0, "det_init seed 0x1337BEEF");
    dw8_det_seed_guest_rng();
    CHECK(rd32(DW8_DET_RNG_MAIN_VA) != expected_main, "different seed changes 0x00AAF1B4");
}

/* ---- Test 5: 600-Frame fnv1a64 Trace & Double-Blind Frame-500 Fault Injection ---- */

static void run_synthetic_600_frames(const char *trace_path, uint64_t perturb_frame) {
    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled       = 1;
    cfg.rng_seed      = DW8_DET_DEFAULT_RNG_SEED;
    cfg.trace_path    = trace_path;
    cfg.perturb_frame = perturb_frame;
    CHECK(dw8_det_init(&cfg) == 0, "init trace %s", trace_path);
    dw8_det_seed_guest_rng();

    for (uint32_t f = 1u; f <= 600u; ++f) {
        /* Step guest 0x00AAF1B4 LCG identically to Launch.exe (x * 0x41C64E6D + 0x3039) */
        uint32_t r = rd32(DW8_DET_RNG_MAIN_VA);
        r = r * 0x41C64E6Du + 0x3039u;
        wr32(DW8_DET_RNG_MAIN_VA, r);

        uint32_t ws    = (f < 120u) ? 2u : 4u;
        uint32_t draws = 500u + (r % 1500u);
        uint32_t ibs   = 320u + (f % 64u);

        dw8_det_record_shader_bind(0, 0xABCDEF0000000000ULL | (uint64_t)(f % 37u));
        dw8_det_record_shader_bind(1, 0x1234560000000000ULL | (uint64_t)((r >> 16) % 53u));
        dw8_det_record_draw(4u, draws * 2u);

        dw8_det_on_present(ws, draws, ibs, NULL);
    }
    dw8_det_shutdown();
}

static int mutate_jsonl_at_frame_500(const char *src_path, const char *dst_path, int truncate_tail) {
    FILE *in = fopen(src_path, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst_path, "wb");
    if (!out) { fclose(in); return -1; }

    char line[2048];
    uint64_t idx = 0;
    while (fgets(line, sizeof(line), in)) {
        idx++;
        if (truncate_tail && idx == 600ULL) {
            break; /* drop frame 600 to test length-mismatch detection */
        }
        if (!truncate_tail && idx == 500ULL) {
            /* Flip last_frame_draws by +1 without even recomputing frame_hash64 */
            char *p = strstr(line, "\"last_frame_draws\":");
            if (p) {
                p += strlen("\"last_frame_draws\":");
                unsigned long v = strtoul(p, NULL, 10);
                const char *comma = strchr(p, ',');
                if (comma) {
                    fwrite(line, 1, (size_t)(p - line), out);
                    fprintf(out, "%lu%s", v ^ 1ul, comma);
                    continue;
                }
            }
        }
        fputs(line, out);
    }
    fclose(in);
    fclose(out);
    return 0;
}

static void test_trace_and_frame_500_fault_injection(void) {
    fprintf(stderr, "=== [5/5] Testing 600-frame fnv1a64 dual-run & frame-500 double-blind fault injection ===\n");

    char tmp_dir[] = "/tmp/dw8_det_test_XXXXXX";
    char *d = mkdtemp(tmp_dir);
    CHECK(d != NULL, "created temp dir");
    if (!d) return;

    char p_run1[512], p_run2[512], p_run3_perturb[512], p_mut500[512], p_trunc[512];
    snprintf(p_run1,         sizeof(p_run1),         "%s/det_trace_run1.jsonl", d);
    snprintf(p_run2,         sizeof(p_run2),         "%s/det_trace_run2.jsonl", d);
    snprintf(p_run3_perturb, sizeof(p_run3_perturb), "%s/det_trace_run3_perturb500.jsonl", d);
    snprintf(p_mut500,       sizeof(p_mut500),       "%s/det_trace_mut500.jsonl", d);
    snprintf(p_trunc,        sizeof(p_trunc),        "%s/det_trace_trunc599.jsonl", d);

    run_synthetic_600_frames(p_run1, 0ULL);
    run_synthetic_600_frames(p_run2, 0ULL);
    run_synthetic_600_frames(p_run3_perturb, 500ULL);

    /* Positive control: Run 1 vs Run 2 -> 0 divergences (first_divergent_frame == -1) */
    dw8_det_compare_result_t cmp_ok;
    int rc_ok = dw8_det_compare_trace_files(p_run1, p_run2, &cmp_ok);
    CHECK(rc_ok == 0 && cmp_ok.first_divergent_frame == -1 &&
          cmp_ok.frames_compared == 600ULL && cmp_ok.length_mismatch == 0,
          "600-frame dual-run 0 divergences (rc=%d first_div=%" PRId64 " frames=%" PRIu64 " reason=%s)",
          rc_ok, cmp_ok.first_divergent_frame, cmp_ok.frames_compared, cmp_ok.reason);

    /* Double-blind fault injection A: runtime perturbation at frame 500 -> first_divergent_frame == 500 */
    dw8_det_compare_result_t cmp_p500;
    int rc_p500 = dw8_det_compare_trace_files(p_run1, p_run3_perturb, &cmp_p500);
    CHECK(rc_p500 == 1 && cmp_p500.first_divergent_frame == 500,
          "runtime perturb at frame 500 caught at exact frame 500 (rc=%d got=%" PRId64 " reason=%s)",
          rc_p500, cmp_p500.first_divergent_frame, cmp_p500.reason);

    /* Double-blind fault injection B: direct 1-bit JSONL corruption at frame 500 -> first_divergent_frame == 500 */
    CHECK(mutate_jsonl_at_frame_500(p_run2, p_mut500, 0) == 0, "created 1-bit mutated trace at frame 500");
    dw8_det_compare_result_t cmp_m500;
    int rc_m500 = dw8_det_compare_trace_files(p_run1, p_mut500, &cmp_m500);
    CHECK(rc_m500 == 1 && cmp_m500.first_divergent_frame == 500,
          "1-bit JSONL tamper at frame 500 caught at exact frame 500 (rc=%d got=%" PRId64 ")",
          rc_m500, cmp_m500.first_divergent_frame);

    /* Double-blind fault injection C: truncated trace at frame 599 -> caught */
    CHECK(mutate_jsonl_at_frame_500(p_run2, p_trunc, 1) == 0, "created truncated 599-frame trace");
    dw8_det_compare_result_t cmp_tr;
    int rc_tr = dw8_det_compare_trace_files(p_run1, p_trunc, &cmp_tr);
    CHECK(rc_tr != 0 && cmp_tr.length_mismatch == 1 && cmp_tr.first_divergent_frame == 600,
          "truncated trace caught (rc=%d len_mismatch=%d first_div=%" PRId64 ")",
          rc_tr, cmp_tr.length_mismatch, cmp_tr.first_divergent_frame);

    unlink(p_run1);
    unlink(p_run2);
    unlink(p_run3_perturb);
    unlink(p_mut500);
    unlink(p_trunc);
    rmdir(d);
}

static int run_cli_compare(int argc, char **argv) {
    const char *path_a = argv[2];
    const char *path_b = argv[3];
    int has_expect = 0;
    int64_t expect_div = -1;

    for (int i = 4; i < argc; ++i) {
        if (strcmp(argv[i], "--expect-first-div") == 0 && i + 1 < argc) {
            expect_div = strtoll(argv[++i], NULL, 10);
            has_expect = 1;
        }
    }

    dw8_det_compare_result_t res;
    int rc = dw8_det_compare_trace_files(path_a, path_b, &res);
    printf("[det-compare] rc=%d first_divergent_frame=%" PRId64 " frames_compared=%" PRIu64
           " frames_a=%" PRIu64 " frames_b=%" PRIu64 " length_mismatch=%d reason=\"%s\"\n",
           rc, res.first_divergent_frame, res.frames_compared,
           res.frames_a, res.frames_b, res.length_mismatch, res.reason);

    if (rc < 0) return 2;
    if (has_expect) {
        if (res.first_divergent_frame != expect_div) {
            fprintf(stderr, "[det-compare] FAIL: expected first_divergent_frame=%" PRId64 ", got %" PRId64 "\n",
                    expect_div, res.first_divergent_frame);
            return 1;
        }
        if (expect_div == -1 && res.length_mismatch != 0) {
            fprintf(stderr, "[det-compare] FAIL: unexpected length_mismatch\n");
            return 1;
        }
        printf("[det-compare] PASS (matched expected first_divergent_frame=%" PRId64 ")\n", expect_div);
        return 0;
    }
    return (rc == 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "--compare") == 0) {
        return run_cli_compare(argc, argv);
    }

    if (dw8_mem_init() != 0) {
        fprintf(stderr, "[FATAL] dw8_mem_init failed\n");
        return 1;
    }
    dw8_x28_ensure_base();

    if (dw8_dispatch_init() != 0) {
        fprintf(stderr, "[FATAL] dw8_dispatch_init failed\n");
        dw8_mem_shutdown();
        return 1;
    }
    dw8_register_all_shims();

    uint32_t stack_bot = 0u;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bot);
    uint32_t tib_va    = dw8_tib_alloc(1000u, stack_top, stack_bot);
    uint32_t scratch   = dw8_heap_alloc(0x8000u, 1);
    if (!stack_top || !tib_va || !scratch) {
        fprintf(stderr, "[FATAL] guest stack/TIB/scratch allocation failed\n");
        return 1;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;

    test_six_clocks_and_tls_isolation(&cpu, scratch);
    test_faudio_sync_800_determinism(scratch);
    test_telemetry_freeze_and_vcomp_serial();
    test_rng_seeding_and_rdata_guard(&cpu, tib_va);
    test_trace_and_frame_500_fault_injection();

    dw8_det_shutdown();
    dw8_win32_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

    fprintf(stderr, "[host_determinism_test] checks_passed=%d checks_failed=%d\n",
            g_checks_passed, g_checks_failed);
    if (g_checks_failed != 0 || g_checks_passed == 0) {
        return 1;
    }
    printf("=== ALL HOST DETERMINISM TESTS PASSED (%d checks) ===\n", g_checks_passed);
    return 0;
}
