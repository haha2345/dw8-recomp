/*
 * host_pc/dw8_det_runtime.c
 *
 * Phase C M3.3 (WP-C2 / RT-C05 / RT-C08):
 * Host-only deterministic runtime implementation.
 * Strictly guarded by DW8_TEST_AUTOMATION and physically excluded from Android.
 */
#define _GNU_SOURCE
#define DW8_DET_RUNTIME_IMPLEMENTATION 1

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include "dw8_det_runtime.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/mem.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DW8_DET_WIN32_FILETIME_EPOCH_DIFF 11644473600ULL
#define DW8_DET_MAX_TLS_SLOTS             128u

static pthread_mutex_t g_det_mtx          = PTHREAD_MUTEX_INITIALIZER;
static int             g_det_enabled      = 0;
static int             g_det_vcomp_serial = 1;
static uint32_t        g_det_rng_seed     = DW8_DET_DEFAULT_RNG_SEED;
static uint64_t        g_det_frame_idx    = 0ULL;
static uint32_t        g_det_reset_gen    = 1u;
static uint64_t        g_det_perturb_frm  = 0ULL;
static pthread_t       g_det_main_thread;
static int             g_det_has_main_thd = 0;

static uint64_t        g_det_vs_ps_hash64 = DW8_DET_FNV1A64_OFFSET_BASIS;
static FILE           *g_det_trace_fp     = NULL;
static char            g_det_trace_path[4096];
static int             g_det_atexit_reg   = 0;

/* Thread-local bounded sub-tick & virtual Sleep state:
 * - g_tls_det_subtick_ns resets to 0 on each new g_det_frame_idx or g_det_reset_gen,
 *   incrementing by +100 ns per intra-frame read query and capped strictly at 1.5 ms.
 * - g_tls_det_sleep_ns advances ONLY on explicit guest KERNEL32!Sleep(ms) (e.g. KTGL's
 *   pre-Present 60 FPS frame limiter L_005C90A0 waiting for +16 ms before Present) and
 *   snaps back to 0 as soon as base_ns(frame_idx) catches up, preserving monotonicity.
 * - Completely isolated per thread: worker queries/sleeps never pollute main thread. */
static _Thread_local uint64_t g_tls_det_seen_frame = UINT64_MAX;
static _Thread_local uint32_t g_tls_det_seen_gen   = 0u;
static _Thread_local uint64_t g_tls_det_subtick_ns = 0ULL;
static _Thread_local uint64_t g_tls_det_sleep_ns   = 0ULL;
static _Thread_local uint64_t g_tls_det_last_ns    = 0ULL;
static _Thread_local uint32_t g_tls_det_sleeps_in_frame = 0u;
static _Thread_local int      g_tls_det_primed     = 0;

static void det_atexit_flush(void) {
    pthread_mutex_lock(&g_det_mtx);
    if (g_det_trace_fp) {
        fflush(g_det_trace_fp);
    }
    pthread_mutex_unlock(&g_det_mtx);
}

static int det_parse_bool_env(const char *val, int default_val) {
    if (!val || !val[0]) return default_val;
    if (strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0 ||
        strcasecmp(val, "off") == 0 || strcasecmp(val, "no") == 0) {
        return 0;
    }
    return 1;
}

static int det_parse_u32_str(const char *s, uint32_t *out_val) {
    if (!s || !s[0] || !out_val) return -1;
    errno = 0;
    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 0);
    if (errno != 0 || !endp || *endp != '\0') return -1;
    *out_val = (uint32_t)v;
    return 0;
}

static int det_parse_u64_str(const char *s, uint64_t *out_val) {
    if (!s || !s[0] || !out_val) return -1;
    errno = 0;
    char *endp = NULL;
    unsigned long long v = strtoull(s, &endp, 0);
    if (errno != 0 || !endp || *endp != '\0') return -1;
    *out_val = (uint64_t)v;
    return 0;
}

uint32_t dw8_det_splitmix32(uint32_t *state) {
    uint32_t z = (*state += 0x9E3779B9u);
    z = (z ^ (z >> 16)) * 0x85EBCA6Bu;
    z = (z ^ (z >> 13)) * 0xC2B2AE35u;
    return z ^ (z >> 16);
}

uint64_t dw8_det_fnv1a64_update(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= DW8_DET_FNV1A64_PRIME;
    }
    return h;
}

static void det_put_le32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v & 0xFFu);
    out[1] = (uint8_t)((v >> 8) & 0xFFu);
    out[2] = (uint8_t)((v >> 16) & 0xFFu);
    out[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void det_put_le64(uint8_t out[8], uint64_t v) {
    for (unsigned i = 0u; i < 8u; ++i) {
        out[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
    }
}

uint64_t dw8_det_compute_frame_hash64(const dw8_det_frame_record_t *rec) {
    if (!rec) return DW8_DET_FNV1A64_OFFSET_BASIS;
    uint8_t buf[32];
    det_put_le64(buf + 0,  rec->frame_idx);
    det_put_le32(buf + 8,  rec->rng_main);
    det_put_le32(buf + 12, rec->world_state);
    det_put_le32(buf + 16, rec->last_frame_draws);
    det_put_le32(buf + 20, rec->active_ib_count);
    det_put_le64(buf + 24, rec->vs_ps_seq_hash64);
    return dw8_det_fnv1a64_update(DW8_DET_FNV1A64_OFFSET_BASIS, buf, sizeof(buf));
}

int dw8_det_init(const dw8_det_config_t *cfg) {
    pthread_mutex_lock(&g_det_mtx);
    if (g_det_trace_fp) {
        fflush(g_det_trace_fp);
        fclose(g_det_trace_fp);
        g_det_trace_fp = NULL;
    }
    g_det_trace_path[0] = '\0';

    int en = (cfg && cfg->enabled) ? 1 : 0;
    uint32_t seed = (cfg && (cfg->rng_seed != 0u || cfg->enabled))
                        ? (cfg->rng_seed ? cfg->rng_seed : DW8_DET_DEFAULT_RNG_SEED)
                        : DW8_DET_DEFAULT_RNG_SEED;
    if (cfg && cfg->rng_seed != 0u) {
        seed = cfg->rng_seed;
    }

    int vcomp_ser = 1;
    const char *env_vs = getenv("DW8_DET_VCOMP_SERIAL");
    if (env_vs && env_vs[0]) {
        vcomp_ser = det_parse_bool_env(env_vs, 1);
    }

    uint64_t perturb = (cfg) ? cfg->perturb_frame : 0ULL;
    if (perturb == 0ULL) {
        const char *env_pf = getenv("DW8_DET_INJECT_PERTURB_FRAME");
        if (env_pf && env_pf[0]) {
            (void)det_parse_u64_str(env_pf, &perturb);
        }
    }

    if (en && cfg && cfg->trace_path && cfg->trace_path[0]) {
        snprintf(g_det_trace_path, sizeof(g_det_trace_path), "%s", cfg->trace_path);
        g_det_trace_fp = fopen(g_det_trace_path, "wb");
        if (!g_det_trace_fp) {
            int err = errno;
            pthread_mutex_unlock(&g_det_mtx);
            fprintf(stderr, "[det] ERROR: failed to open trace file '%s': %s\n",
                    cfg->trace_path, strerror(err));
            return -1;
        }
        setvbuf(g_det_trace_fp, NULL, _IOLBF, 0);
        if (!g_det_atexit_reg) {
            atexit(det_atexit_flush);
            g_det_atexit_reg = 1;
        }
    }

    g_det_main_thread  = pthread_self();
    g_det_has_main_thd = 1;
    g_det_rng_seed     = seed;
    g_det_perturb_frm  = perturb;
    __atomic_store_n(&g_det_vcomp_serial, en ? vcomp_ser : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_det_frame_idx, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_det_vs_ps_hash64, DW8_DET_FNV1A64_OFFSET_BASIS, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_det_reset_gen, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_det_enabled, en, __ATOMIC_SEQ_CST);

    if (en) {
        /* Freeze dynamic host frame-time step governor & enforce 800-sample FAudio quantum */
        setenv("DW8_DETERMINISTIC", "1", 1);
        setenv("DW8_FRAME_STEP_GOV", "0", 1);
        setenv("DW8_AUDIO_QUANTUM", "800", 1);
    }

    g_tls_det_primed          = 0;
    g_tls_det_seen_frame      = UINT64_MAX;
    g_tls_det_subtick_ns      = 0ULL;
    g_tls_det_sleep_ns        = 0ULL;
    g_tls_det_last_ns         = 0ULL;
    g_tls_det_sleeps_in_frame = 0u;
    pthread_mutex_unlock(&g_det_mtx);

    if (en) {
        fprintf(stderr,
                "[det] DW8_DETERMINISTIC=1 active (rng_seed=0x%08X vcomp_serial=%d perturb_frame=%" PRIu64 " trace=%s)\n",
                seed, vcomp_ser, perturb,
                g_det_trace_path[0] ? g_det_trace_path : "<none>");
    }
    return 0;
}

int dw8_det_init_from_env_and_cli(int cli_det_set, int cli_det_val,
                                  int cli_seed_set, uint32_t cli_seed,
                                  const char *cli_trace_path) {
    int en = 0;
    if (cli_det_set) {
        en = cli_det_val ? 1 : 0;
    } else {
        en = det_parse_bool_env(getenv("DW8_DETERMINISTIC"), 0);
    }

    uint32_t seed = DW8_DET_DEFAULT_RNG_SEED;
    if (cli_seed_set) {
        seed = cli_seed;
    } else {
        const char *env_seed = getenv("DW8_RNG_SEED");
        if (env_seed && env_seed[0]) {
            if (det_parse_u32_str(env_seed, &seed) != 0) {
                fprintf(stderr, "[det] ERROR: invalid DW8_RNG_SEED='%s'\n", env_seed);
                return -1;
            }
        }
    }

    const char *trace_p = (cli_trace_path && cli_trace_path[0])
                              ? cli_trace_path
                              : getenv("DW8_DET_TRACE");

    uint64_t perturb = 0ULL;
    const char *env_pf = getenv("DW8_DET_INJECT_PERTURB_FRAME");
    if (env_pf && env_pf[0]) {
        if (det_parse_u64_str(env_pf, &perturb) != 0) {
            fprintf(stderr, "[det] ERROR: invalid DW8_DET_INJECT_PERTURB_FRAME='%s'\n", env_pf);
            return -1;
        }
    }

    dw8_det_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled       = en;
    cfg.rng_seed      = seed;
    cfg.trace_path    = (trace_p && trace_p[0]) ? trace_p : NULL;
    cfg.perturb_frame = perturb;
    return dw8_det_init(&cfg);
}

void dw8_det_shutdown(void) {
    pthread_mutex_lock(&g_det_mtx);
    __atomic_store_n(&g_det_enabled, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_det_vcomp_serial, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_det_frame_idx, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_det_vs_ps_hash64, DW8_DET_FNV1A64_OFFSET_BASIS, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_det_reset_gen, 1u, __ATOMIC_SEQ_CST);
    g_det_perturb_frm  = 0ULL;
    g_det_has_main_thd = 0;
    if (g_det_trace_fp) {
        fflush(g_det_trace_fp);
        fclose(g_det_trace_fp);
        g_det_trace_fp = NULL;
    }
    g_det_trace_path[0] = '\0';
    pthread_mutex_unlock(&g_det_mtx);
}

void dw8_det_reset(void) {
    pthread_mutex_lock(&g_det_mtx);
    __atomic_store_n(&g_det_frame_idx, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_det_vs_ps_hash64, DW8_DET_FNV1A64_OFFSET_BASIS, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_det_reset_gen, 1u, __ATOMIC_SEQ_CST);
    g_tls_det_primed          = 0;
    g_tls_det_seen_frame      = UINT64_MAX;
    g_tls_det_subtick_ns      = 0ULL;
    g_tls_det_sleep_ns        = 0ULL;
    g_tls_det_last_ns         = 0ULL;
    g_tls_det_sleeps_in_frame = 0u;
    int en = __atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_det_mtx);

    if (en) {
        dw8_det_seed_guest_rng();
    }
}

int dw8_det_is_enabled(void) {
    return __atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE);
}

int dw8_det_is_main_thread(void) {
    if (!g_det_has_main_thd) return 1;
    return pthread_equal(pthread_self(), g_det_main_thread) ? 1 : 0;
}

uint32_t dw8_det_get_rng_seed(void) {
    return __atomic_load_n(&g_det_rng_seed, __ATOMIC_ACQUIRE);
}

int dw8_det_vcomp_serial_enabled(void) {
    if (!__atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE)) return 0;
    return __atomic_load_n(&g_det_vcomp_serial, __ATOMIC_ACQUIRE);
}

void dw8_det_set_perturb_frame(uint64_t frame_idx) {
    __atomic_store_n(&g_det_perturb_frm, frame_idx, __ATOMIC_SEQ_CST);
}

uint64_t dw8_det_get_perturb_frame(void) {
    return __atomic_load_n(&g_det_perturb_frm, __ATOMIC_ACQUIRE);
}

uint64_t dw8_det_get_frame_idx(void) {
    return __atomic_load_n(&g_det_frame_idx, __ATOMIC_ACQUIRE);
}

uint64_t dw8_det_frame_base_ns(uint64_t frame_idx) {
    /* Exact integer floor(frame_idx * 1e9 / 60) with zero overflow or FP drift */
    uint64_t whole_sec = frame_idx / 60ULL;
    uint64_t rem_frm   = frame_idx % 60ULL;
    return whole_sec * 1000000000ULL + (rem_frm * 1000000000ULL) / 60ULL;
}

static int det_sync_tls_clock_frame(uint32_t gen, uint64_t fidx, uint64_t base) {
    if (!g_tls_det_primed || g_tls_det_seen_gen != gen) {
        g_tls_det_primed          = 1;
        g_tls_det_seen_gen        = gen;
        g_tls_det_seen_frame      = fidx;
        g_tls_det_subtick_ns      = 0ULL;
        g_tls_det_sleep_ns        = 0ULL;
        g_tls_det_last_ns         = base;
        g_tls_det_sleeps_in_frame = 0u;
        return 1;
    }
    if (g_tls_det_seen_frame != fidx) {
        g_tls_det_seen_frame      = fidx;
        g_tls_det_subtick_ns      = 0ULL;
        g_tls_det_sleeps_in_frame = 0u;
        /* Snap virtual sleep offset back to 0 when base_ns(fidx) catches up,
         * while preserving strict per-thread monotonicity if Sleep exceeded 16.67 ms. */
        g_tls_det_sleep_ns        = (g_tls_det_last_ns > base) ? (g_tls_det_last_ns - base) : 0ULL;
        g_tls_det_last_ns         = base + g_tls_det_sleep_ns;
        return 1;
    }
    return 0;
}

uint64_t dw8_det_clock_ns(void) {
    uint32_t gen  = __atomic_load_n(&g_det_reset_gen, __ATOMIC_ACQUIRE);
    uint64_t fidx = __atomic_load_n(&g_det_frame_idx, __ATOMIC_ACQUIRE);
    uint64_t base = dw8_det_frame_base_ns(fidx);

    if (det_sync_tls_clock_frame(gen, fidx, base)) {
        return g_tls_det_last_ns;
    }

    if (g_tls_det_subtick_ns < DW8_DET_SUBTICK_MAX_NS) {
        uint64_t next = g_tls_det_subtick_ns + DW8_DET_SUBTICK_STEP_NS;
        g_tls_det_subtick_ns = (next > DW8_DET_SUBTICK_MAX_NS) ? DW8_DET_SUBTICK_MAX_NS : next;
    }
    uint64_t cur = base + g_tls_det_sleep_ns + g_tls_det_subtick_ns;
    if (cur < g_tls_det_last_ns) {
        cur = g_tls_det_last_ns;
    }
    g_tls_det_last_ns = cur;
    return cur;
}

void dw8_det_sleep_ms(uint32_t ms) {
    uint32_t gen  = __atomic_load_n(&g_det_reset_gen, __ATOMIC_ACQUIRE);
    uint64_t fidx = __atomic_load_n(&g_det_frame_idx, __ATOMIC_ACQUIRE);
    uint64_t base = dw8_det_frame_base_ns(fidx);

    (void)det_sync_tls_clock_frame(gen, fidx, base);

    uint64_t step_ns;
    if (ms == 0u) {
        step_ns = 100000ULL; /* 0.1 ms step for sub-ms Sleep(0) QPC pacing */
    } else {
        uint32_t clamped_ms = (ms > 1000u) ? 1000u : ms;
        step_ns = (uint64_t)clamped_ms * 1000000ULL;
    }
    g_tls_det_sleep_ns += step_ns;
    uint64_t cur = base + g_tls_det_sleep_ns + g_tls_det_subtick_ns;
    if (cur > g_tls_det_last_ns) {
        g_tls_det_last_ns = cur;
    }
    if (++g_tls_det_sleeps_in_frame >= 64u) {
        sched_yield();
    }
}

uint32_t dw8_det_time_get_time_ms(void) {
    return (uint32_t)(dw8_det_clock_ns() / 1000000ULL);
}

uint32_t dw8_det_get_tick_count_ms(void) {
    return (uint32_t)(dw8_det_clock_ns() / 1000000ULL);
}

uint64_t dw8_det_qpc_ticks(void) {
    return dw8_det_clock_ns();
}

uint64_t dw8_det_qpf_hz(void) {
    return 1000000000ULL;
}

uint64_t dw8_det_system_time_as_filetime(void) {
    uint64_t virt_ns  = dw8_det_clock_ns();
    uint64_t unix_sec = DW8_DET_WALL_ANCHOR_UNIX_SEC + (virt_ns / 1000000000ULL);
    uint64_t rem_ns   = virt_ns % 1000000000ULL;
    return (unix_sec + DW8_DET_WIN32_FILETIME_EPOCH_DIFF) * 10000000ULL + (rem_ns / 100ULL);
}

void dw8_det_get_local_time_fields(uint16_t out_fields[8]) {
    if (!out_fields) return;
    uint64_t virt_ns  = dw8_det_clock_ns();
    time_t   unix_sec = (time_t)(DW8_DET_WALL_ANCHOR_UNIX_SEC + (virt_ns / 1000000000ULL));
    uint32_t rem_ms   = (uint32_t)((virt_ns % 1000000000ULL) / 1000000ULL);
    struct tm tm_utc;
    memset(&tm_utc, 0, sizeof(tm_utc));
    /* Always use gmtime_r (pure UTC) so host TZ never affects deterministic GetLocalTime */
    gmtime_r(&unix_sec, &tm_utc);
    out_fields[0] = (uint16_t)(tm_utc.tm_year + 1900);
    out_fields[1] = (uint16_t)(tm_utc.tm_mon + 1);
    out_fields[2] = (uint16_t)tm_utc.tm_wday;
    out_fields[3] = (uint16_t)tm_utc.tm_mday;
    out_fields[4] = (uint16_t)tm_utc.tm_hour;
    out_fields[5] = (uint16_t)tm_utc.tm_min;
    out_fields[6] = (uint16_t)tm_utc.tm_sec;
    out_fields[7] = (uint16_t)rem_ms;
}

uint64_t dw8_det_dshow_now_ns(void) {
    return dw8_det_clock_ns();
}

uint64_t dw8_det_advance_frame(void) {
    return __atomic_add_fetch(&g_det_frame_idx, 1ULL, __ATOMIC_SEQ_CST);
}

/* ---- RNG Seeding & Strict .rdata Write Guard ---- */

int dw8_det_is_writable_guest_rng_va(uint32_t va) {
    if (!g_dw8_mem_base) return 0;
    if ((va & 3u) != 0u) return 0;
    /* Explicitly block PE .text [0x00400000, 0x009D3000) and .rdata [0x009D3000, 0x00A49C00)
     * (e.g. 0x00A21654 = 2^32 float constant, 0x00A217D8 = pi/180 double constant). */
    if (va < DW8_DET_PE_DATA_BEGIN) return 0;
    if (va >= DW8_DET_PE_RDATA_BEGIN && va < DW8_DET_PE_RDATA_END) return 0;

    int in_data = (va >= DW8_DET_PE_DATA_BEGIN && va <= (DW8_DET_PE_DATA_END - 4u));
    int in_heap = (va >= DW8_HEAP_BASE && va <= (DW8_HEAP_END - 4u));
    if (!in_data && !in_heap) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, 4u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 4u)) return 0;
    return 1;
}

int dw8_det_write_guest_rng_slot(uint32_t va, uint32_t val) {
    if (!dw8_det_is_writable_guest_rng_va(va)) {
        return -1;
    }
    dw8_x28_ensure_base();
    wr32(va, val);
    return 0;
}

static uint32_t det_compute_thread_ptd_seed(uint32_t base_seed, uint32_t tid) {
    uint32_t sm = base_seed ^ (tid * 0x9E3779B9u) ^ 0xA5A55A5Au;
    return dw8_det_splitmix32(&sm);
}

void dw8_det_seed_thread_ptd(uint32_t fs_base, uint32_t tid) {
    if (!__atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE)) return;
    if (!g_dw8_mem_base) return;
    if (fs_base < DW8_TIB_BASE || fs_base + DW8_TIB_STRIDE > DW8_TIB_END) return;
    if (!dw8_mem_is_committed(DW8_DET_CRT_FLS_IDX_VA, 4u) ||
        !dw8_mem_is_committed(fs_base, DW8_TIB_STRIDE)) {
        return;
    }

    dw8_x28_ensure_base();
    uint32_t fls_idx = rd32(DW8_DET_CRT_FLS_IDX_VA);
    if (fls_idx >= DW8_DET_MAX_TLS_SLOTS) return;

    uint32_t ptd_va = rd32(fs_base + 0x100u + fls_idx * 4u);
    if (ptd_va < DW8_HEAP_BASE || ptd_va > (DW8_HEAP_END - 0x40u)) return;
    if (!dw8_mem_is_committed(ptd_va, 0x40u)) return;

    /* Inside MSVC _getptd_noexit (L_005B8FEE):
     *   1) _calloc_crt(1, 0x214) -> [ptd+0x00] (_tid) == 0
     *   2) _initptd(ptd, 0)      -> [ptd+0x14] (_holdrand) == 1
     *   3) GetCurrentThreadId()  -> called right before [ptd+0x00] = tid!
     * Only seed newly allocated PTDs (when _tid == 0) so active srand/rand streams aren't clobbered. */
    if (rd32(ptd_va + 0x00u) == 0u) {
        uint32_t seed = det_compute_thread_ptd_seed(dw8_det_get_rng_seed(), tid);
        (void)dw8_det_write_guest_rng_slot(ptd_va + DW8_DET_PTD_HOLDRAND_OFF, seed);
    }
}

void dw8_det_seed_guest_rng(void) {
    if (!g_dw8_mem_base) return;
    dw8_x28_ensure_base();

    uint32_t base_seed = dw8_det_get_rng_seed();
    uint32_t sm = base_seed;
    uint32_t s_main = dw8_det_splitmix32(&sm);

    /* 1. Seed primary 448-site LCG state in writable .data (0x00AAF1B4) */
    (void)dw8_det_write_guest_rng_slot(DW8_DET_RNG_MAIN_VA, s_main);

    /* 2. Seed all currently allocated per-thread CRT [ptd + 0x14] slots across active TIBs */
    if (dw8_mem_is_committed(DW8_DET_CRT_FLS_IDX_VA, 4u)) {
        uint32_t fls_idx = rd32(DW8_DET_CRT_FLS_IDX_VA);
        if (fls_idx < DW8_DET_MAX_TLS_SLOTS) {
            for (uint32_t tib = DW8_TIB_BASE; tib + DW8_TIB_STRIDE <= DW8_TIB_END; tib += DW8_TIB_STRIDE) {
                if (!dw8_mem_is_committed(tib, DW8_TIB_STRIDE)) continue;
                /* TIB self pointer at FS:[0x18] == tib when active */
                if (rd32(tib + 0x18u) != tib) continue;
                uint32_t tid    = rd32(tib + 0x24u);
                uint32_t ptd_va = rd32(tib + 0x100u + fls_idx * 4u);
                if (ptd_va >= DW8_HEAP_BASE && ptd_va <= (DW8_HEAP_END - 0x40u) &&
                    dw8_mem_is_committed(ptd_va, 0x40u)) {
                    uint32_t pseed = det_compute_thread_ptd_seed(base_seed, tid);
                    (void)dw8_det_write_guest_rng_slot(ptd_va + DW8_DET_PTD_HOLDRAND_OFF, pseed);
                }
            }
        }
    }
}

/* ---- Per-frame fnv1a64 shader/draw hash & trace emission ---- */

void dw8_det_record_shader_bind(int is_ps, uint64_t shader_token) {
    if (!__atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE)) return;
    uint8_t pkt[9];
    pkt[0] = is_ps ? 0x50u : 0x56u; /* 'P' or 'V' */
    det_put_le64(pkt + 1, shader_token);
    uint64_t cur = __atomic_load_n(&g_det_vs_ps_hash64, __ATOMIC_RELAXED);
    uint64_t nxt = dw8_det_fnv1a64_update(cur, pkt, sizeof(pkt));
    __atomic_store_n(&g_det_vs_ps_hash64, nxt, __ATOMIC_RELAXED);
}

void dw8_det_record_draw(uint32_t prim_type, uint32_t prim_count) {
    if (!__atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE)) return;
    uint8_t pkt[9];
    pkt[0] = 0x44u; /* 'D' */
    det_put_le32(pkt + 1, prim_type);
    det_put_le32(pkt + 5, prim_count);
    uint64_t cur = __atomic_load_n(&g_det_vs_ps_hash64, __ATOMIC_RELAXED);
    uint64_t nxt = dw8_det_fnv1a64_update(cur, pkt, sizeof(pkt));
    __atomic_store_n(&g_det_vs_ps_hash64, nxt, __ATOMIC_RELAXED);
}

uint64_t dw8_det_get_vs_ps_seq_hash64(void) {
    return __atomic_load_n(&g_det_vs_ps_hash64, __ATOMIC_ACQUIRE);
}

void dw8_det_on_present(uint32_t world_state,
                        uint32_t last_frame_draws,
                        uint32_t active_ib_count,
                        dw8_det_frame_record_t *out_rec) {
    if (!__atomic_load_n(&g_det_enabled, __ATOMIC_ACQUIRE)) return;

    uint64_t frame_idx = dw8_det_advance_frame();
    uint64_t seq_hash  = __atomic_exchange_n(&g_det_vs_ps_hash64,
                                             DW8_DET_FNV1A64_OFFSET_BASIS,
                                             __ATOMIC_SEQ_CST);

    uint32_t rng_main = 0u;
    if (g_dw8_mem_base && dw8_mem_is_committed(DW8_DET_RNG_MAIN_VA, 4u)) {
        dw8_x28_ensure_base();
        rng_main = rd32(DW8_DET_RNG_MAIN_VA);
    }

    uint64_t perturb = __atomic_load_n(&g_det_perturb_frm, __ATOMIC_ACQUIRE);
    if (perturb > 0ULL && frame_idx == perturb) {
        rng_main ^= 1u;
        seq_hash ^= 1ULL;
        if (g_dw8_mem_base && dw8_det_is_writable_guest_rng_va(DW8_DET_RNG_MAIN_VA)) {
            dw8_x28_ensure_base();
            wr32(DW8_DET_RNG_MAIN_VA, rng_main);
        }
    }

    dw8_det_frame_record_t rec;
    rec.frame_idx         = frame_idx;
    rec.rng_main          = rng_main;
    rec.world_state       = world_state;
    rec.last_frame_draws  = last_frame_draws;
    rec.active_ib_count   = active_ib_count;
    rec.vs_ps_seq_hash64  = seq_hash;
    rec.frame_hash64      = dw8_det_compute_frame_hash64(&rec);

    pthread_mutex_lock(&g_det_mtx);
    if (g_det_trace_fp) {
        fprintf(g_det_trace_fp,
                "{\"frame_idx\":%" PRIu64 ",\"rng_main\":%u,\"world_state\":%u,"
                "\"last_frame_draws\":%u,\"active_ib_count\":%u,"
                "\"vs_ps_seq_hash64\":\"0x%016" PRIx64 "\","
                "\"frame_hash64\":\"0x%016" PRIx64 "\"}\n",
                rec.frame_idx,
                rec.rng_main,
                rec.world_state,
                rec.last_frame_draws,
                rec.active_ib_count,
                rec.vs_ps_seq_hash64,
                rec.frame_hash64);
    }
    pthread_mutex_unlock(&g_det_mtx);

    if (out_rec) {
        *out_rec = rec;
    }
}

/* ---- O(N) JSONL Trace Parser & Divergence Detector ---- */

static int det_extract_json_u64(const char *line, const char *key, uint64_t *out_val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return -1;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    int quoted = 0;
    if (*p == '"') {
        quoted = 1;
        p++;
    }
    errno = 0;
    char *endp = NULL;
    unsigned long long v = strtoull(p, &endp, 0);
    if (errno != 0 || !endp || endp == p) return -1;
    if (quoted) {
        if (*endp != '"') return -1;
    }
    *out_val = (uint64_t)v;
    return 0;
}

static int det_parse_trace_line(const char *line, dw8_det_frame_record_t *out) {
    uint64_t fidx = 0, rng = 0, ws = 0, draws = 0, ib = 0, vsps = 0, fhash = 0;
    if (det_extract_json_u64(line, "frame_idx",        &fidx)  != 0) return -1;
    if (det_extract_json_u64(line, "rng_main",         &rng)   != 0) return -1;
    if (det_extract_json_u64(line, "world_state",      &ws)    != 0) return -1;
    if (det_extract_json_u64(line, "last_frame_draws", &draws) != 0) return -1;
    if (det_extract_json_u64(line, "active_ib_count",  &ib)    != 0) return -1;
    if (det_extract_json_u64(line, "vs_ps_seq_hash64", &vsps)  != 0) return -1;
    if (det_extract_json_u64(line, "frame_hash64",     &fhash) != 0) return -1;

    out->frame_idx        = fidx;
    out->rng_main         = (uint32_t)rng;
    out->world_state      = (uint32_t)ws;
    out->last_frame_draws = (uint32_t)draws;
    out->active_ib_count  = (uint32_t)ib;
    out->vs_ps_seq_hash64 = vsps;
    out->frame_hash64     = fhash;
    return 0;
}

static int det_read_next_nonempty_line(FILE *fp, char *buf, size_t cap) {
    while (fgets(buf, (int)cap, fp)) {
        const char *p = buf;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '\0') return 1;
    }
    return 0;
}

int dw8_det_compare_trace_files(const char *path_a,
                                const char *path_b,
                                dw8_det_compare_result_t *out_res) {
    dw8_det_compare_result_t res;
    memset(&res, 0, sizeof(res));
    res.first_divergent_frame = -1;

    if (!path_a || !path_b) {
        snprintf(res.reason, sizeof(res.reason), "null trace path");
        if (out_res) *out_res = res;
        return -1;
    }

    FILE *fa = fopen(path_a, "rb");
    if (!fa) {
        snprintf(res.reason, sizeof(res.reason), "failed to open trace A '%s'", path_a);
        if (out_res) *out_res = res;
        return -1;
    }
    FILE *fb = fopen(path_b, "rb");
    if (!fb) {
        fclose(fa);
        snprintf(res.reason, sizeof(res.reason), "failed to open trace B '%s'", path_b);
        if (out_res) *out_res = res;
        return -1;
    }

    char line_a[2048];
    char line_b[2048];

    for (;;) {
        int has_a = det_read_next_nonempty_line(fa, line_a, sizeof(line_a));
        int has_b = det_read_next_nonempty_line(fb, line_b, sizeof(line_b));

        if (!has_a && !has_b) {
            break;
        }
        if (has_a && !has_b) {
            dw8_det_frame_record_t ra;
            if (det_parse_trace_line(line_a, &ra) == 0 && res.first_divergent_frame < 0) {
                res.first_divergent_frame = (int64_t)ra.frame_idx;
            } else if (res.first_divergent_frame < 0) {
                res.first_divergent_frame = (int64_t)(res.frames_compared + 1ULL);
            }
            res.frames_a++;
            res.length_mismatch = 1;
            while (det_read_next_nonempty_line(fa, line_a, sizeof(line_a))) {
                res.frames_a++;
            }
            if (!res.reason[0]) {
                snprintf(res.reason, sizeof(res.reason),
                         "trace length mismatch (frames_a=%" PRIu64 " > frames_b=%" PRIu64 ")",
                         res.frames_a, res.frames_b);
            }
            break;
        }
        if (!has_a && has_b) {
            dw8_det_frame_record_t rb;
            if (det_parse_trace_line(line_b, &rb) == 0 && res.first_divergent_frame < 0) {
                res.first_divergent_frame = (int64_t)rb.frame_idx;
            } else if (res.first_divergent_frame < 0) {
                res.first_divergent_frame = (int64_t)(res.frames_compared + 1ULL);
            }
            res.frames_b++;
            res.length_mismatch = 1;
            while (det_read_next_nonempty_line(fb, line_b, sizeof(line_b))) {
                res.frames_b++;
            }
            if (!res.reason[0]) {
                snprintf(res.reason, sizeof(res.reason),
                         "trace length mismatch (frames_a=%" PRIu64 " < frames_b=%" PRIu64 ")",
                         res.frames_a, res.frames_b);
            }
            break;
        }

        res.frames_a++;
        res.frames_b++;

        dw8_det_frame_record_t ra, rb;
        if (det_parse_trace_line(line_a, &ra) != 0 || det_parse_trace_line(line_b, &rb) != 0) {
            fclose(fa);
            fclose(fb);
            snprintf(res.reason, sizeof(res.reason),
                     "malformed JSONL at line %" PRIu64, res.frames_a);
            if (out_res) *out_res = res;
            return -1;
        }

        res.frames_compared++;

        uint64_t calc_a = dw8_det_compute_frame_hash64(&ra);
        uint64_t calc_b = dw8_det_compute_frame_hash64(&rb);

        int diverged = (ra.frame_idx != rb.frame_idx) ||
                       (ra.rng_main != rb.rng_main) ||
                       (ra.world_state != rb.world_state) ||
                       (ra.last_frame_draws != rb.last_frame_draws) ||
                       (ra.active_ib_count != rb.active_ib_count) ||
                       (ra.vs_ps_seq_hash64 != rb.vs_ps_seq_hash64) ||
                       (ra.frame_hash64 != rb.frame_hash64) ||
                       (ra.frame_hash64 != calc_a) ||
                       (rb.frame_hash64 != calc_b);

        if (diverged && res.first_divergent_frame < 0) {
            res.first_divergent_frame = (int64_t)ra.frame_idx;
            snprintf(res.reason, sizeof(res.reason),
                     "diverged at frame %" PRIu64 " (rng:%u/%u ws:%u/%u draws:%u/%u ib:%u/%u "
                     "vsps:0x%016" PRIx64 "/0x%016" PRIx64 " hash:0x%016" PRIx64 "/0x%016" PRIx64 ")",
                     ra.frame_idx,
                     ra.rng_main, rb.rng_main,
                     ra.world_state, rb.world_state,
                     ra.last_frame_draws, rb.last_frame_draws,
                     ra.active_ib_count, rb.active_ib_count,
                     ra.vs_ps_seq_hash64, rb.vs_ps_seq_hash64,
                     ra.frame_hash64, rb.frame_hash64);
        }
    }

    fclose(fa);
    fclose(fb);

    if (res.frames_a == 0ULL || res.frames_b == 0ULL) {
        snprintf(res.reason, sizeof(res.reason), "empty trace file (refusing silent pass)");
        if (out_res) *out_res = res;
        return -1;
    }

    if (res.first_divergent_frame < 0 && !res.length_mismatch) {
        snprintf(res.reason, sizeof(res.reason),
                 "0 divergences across %" PRIu64 " frames", res.frames_compared);
    }

    if (out_res) *out_res = res;
    return (res.first_divergent_frame < 0 && !res.length_mismatch) ? 0 : 1;
}

#else
typedef int dw8_det_runtime_disabled_tu_t;
#endif /* DW8_TEST_AUTOMATION */
