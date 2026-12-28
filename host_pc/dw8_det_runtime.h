/*
 * host_pc/dw8_det_runtime.h
 *
 * Phase C M3.3 (WP-C2 / RT-C05 / RT-C08):
 * Host-only deterministic runtime for DW8_DETERMINISTIC=1:
 *   - All 6 clocks virtualized (5 Win32 clocks + dshow_now_ns) anchored to
 *     dev_Present frame index (base_ns = floor(frame_idx * 1e9 / 60)) with
 *     thread-local bounded sub-tick (+100 ns/query, capped at 1.5 ms) and
 *     UTC wall-clock anchor 2026-01-01T12:00:00.000Z.
 *   - SplitMix32 RNG seeding for writable .data 0x00AAF1B4 + per-thread CRT
 *     [ptd+0x14], with strict .rdata [0x009D3000, 0x00A49C00) write rejection.
 *   - VCOMP serial default (DW8_DET_VCOMP_SERIAL=1, overridable to 0 for S3b).
 *   - Per-frame fnv1a64 trace JSONL writer, double-blind fault injector
 *     (DW8_DET_INJECT_PERTURB_FRAME), and O(N) divergence comparator.
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds; active ONLY
 * when compiled with -DDW8_TEST_AUTOMATION=1.
 */
#ifndef DW8_DET_RUNTIME_H
#define DW8_DET_RUNTIME_H

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(DW8_DET_RUNTIME_IMPLEMENTATION) && (defined(__GNUC__) || defined(__clang__))
#define DW8_DET_API __attribute__((weak))
#else
#define DW8_DET_API
#endif

#define DW8_DET_DEFAULT_RNG_SEED          0xC0DEC0DEu
#define DW8_DET_SUBTICK_STEP_NS           100ULL
#define DW8_DET_SUBTICK_MAX_NS            1500000ULL  /* 1.5 ms cap (< 16.666 ms frame) */
#define DW8_DET_WALL_ANCHOR_UNIX_SEC      1767268800ULL /* 2026-01-01T12:00:00.000Z */
#define DW8_DET_FAUDIO_SAMPLES_PER_FRAME  800u        /* 48000 Hz / 60 fps */
#define DW8_DET_FIXED_PID                 4096u

/* Launch.exe PE32 fixed virtual address ranges (no ASLR, ImageBase=0x00400000) */
#define DW8_DET_PE_RDATA_BEGIN            0x009D3000u
#define DW8_DET_PE_RDATA_END              0x00A49C00u
#define DW8_DET_PE_DATA_BEGIN             0x00A4A000u
#define DW8_DET_PE_DATA_END               0x00D2D000u

/* Verified Launch.exe RNG & CRT PTD anchors (ERR-C02) */
#define DW8_DET_RNG_MAIN_VA               0x00AAF1B4u /* 448-site 0x41C64E6D LCG in .data */
#define DW8_DET_CRT_FLS_IDX_VA            0x00A4CE2Cu /* MSVC CRT __flsindex for _getptd */
#define DW8_DET_PTD_HOLDRAND_OFF          0x14u       /* _tiddata::_holdrand */

/* FNV-1a 64-bit constants */
#define DW8_DET_FNV1A64_OFFSET_BASIS      14695981039346656037ULL
#define DW8_DET_FNV1A64_PRIME             1099511628211ULL

typedef struct dw8_det_config {
    int         enabled;
    uint32_t    rng_seed;
    const char *trace_path;
    uint64_t    perturb_frame; /* 0 = disabled; N > 0 = inject 1-bit fault at frame N */
} dw8_det_config_t;

typedef struct dw8_det_frame_record {
    uint64_t frame_idx;
    uint32_t rng_main;
    uint32_t world_state;
    uint32_t last_frame_draws;
    uint32_t active_ib_count;
    uint64_t vs_ps_seq_hash64;
    uint64_t frame_hash64;
} dw8_det_frame_record_t;

typedef struct dw8_det_compare_result {
    int64_t  first_divergent_frame; /* -1 when 0 divergences */
    uint64_t frames_compared;
    uint64_t frames_a;
    uint64_t frames_b;
    int      length_mismatch;
    char     reason[256];
} dw8_det_compare_result_t;

/* Lifecycle & configuration */
DW8_DET_API int      dw8_det_init(const dw8_det_config_t *cfg);
DW8_DET_API int      dw8_det_init_from_env_and_cli(int cli_det_set, int cli_det_val,
                                                   int cli_seed_set, uint32_t cli_seed,
                                                   const char *cli_trace_path);
DW8_DET_API void     dw8_det_shutdown(void);
DW8_DET_API void     dw8_det_reset(void);
DW8_DET_API int      dw8_det_is_enabled(void);
DW8_DET_API int      dw8_det_is_main_thread(void);
DW8_DET_API uint32_t dw8_det_get_rng_seed(void);
DW8_DET_API int      dw8_det_vcomp_serial_enabled(void);
DW8_DET_API void     dw8_det_set_perturb_frame(uint64_t frame_idx);
DW8_DET_API uint64_t dw8_det_get_perturb_frame(void);

/* Virtualized 6-clock queries (5 Win32 clocks + DirectShow dshow_now_ns) */
DW8_DET_API uint64_t dw8_det_get_frame_idx(void);
DW8_DET_API uint64_t dw8_det_frame_base_ns(uint64_t frame_idx);
DW8_DET_API uint64_t dw8_det_clock_ns(void);
DW8_DET_API uint32_t dw8_det_time_get_time_ms(void);
DW8_DET_API uint32_t dw8_det_get_tick_count_ms(void);
DW8_DET_API uint64_t dw8_det_qpc_ticks(void);
DW8_DET_API uint64_t dw8_det_qpf_hz(void);
DW8_DET_API uint64_t dw8_det_system_time_as_filetime(void);
DW8_DET_API void     dw8_det_get_local_time_fields(uint16_t out_fields[8]);
DW8_DET_API uint64_t dw8_det_dshow_now_ns(void);
DW8_DET_API void     dw8_det_sleep_ms(uint32_t ms);
DW8_DET_API uint64_t dw8_det_advance_frame(void);

/* RNG SplitMix32 seeding & .rdata write protection */
DW8_DET_API uint32_t dw8_det_splitmix32(uint32_t *state);
DW8_DET_API int      dw8_det_is_writable_guest_rng_va(uint32_t va);
DW8_DET_API int      dw8_det_write_guest_rng_slot(uint32_t va, uint32_t val);
DW8_DET_API void     dw8_det_seed_guest_rng(void);
DW8_DET_API void     dw8_det_seed_thread_ptd(uint32_t fs_base, uint32_t tid);

/* Per-frame fnv1a64 shader/draw hash, JSONL trace emission & O(N) comparator */
DW8_DET_API uint64_t dw8_det_fnv1a64_update(uint64_t h, const void *data, size_t len);
DW8_DET_API void     dw8_det_record_shader_bind(int is_ps, uint64_t shader_token);
DW8_DET_API void     dw8_det_record_draw(uint32_t prim_type, uint32_t prim_count);
DW8_DET_API uint64_t dw8_det_get_vs_ps_seq_hash64(void);
DW8_DET_API uint64_t dw8_det_compute_frame_hash64(const dw8_det_frame_record_t *rec);
DW8_DET_API void     dw8_det_on_present(uint32_t world_state,
                                        uint32_t last_frame_draws,
                                        uint32_t active_ib_count,
                                        dw8_det_frame_record_t *out_rec);
DW8_DET_API int      dw8_det_compare_trace_files(const char *path_a,
                                                 const char *path_b,
                                                 dw8_det_compare_result_t *out_res);

/* Cooperative guest Win32 worker serialization & frame-boundary quiescence (kernel32_shim.c) */
DW8_DET_API void     dw8_det_k32_enter_main_guest(void);
DW8_DET_API void     dw8_det_k32_leave_main_guest(void);
DW8_DET_API void     dw8_det_k32_wait_workers_quiescent(void);
DW8_DET_API void     dw8_det_k32_on_frame_advance(uint64_t new_frame_idx);
DW8_DET_API void     dw8_det_k32_poll_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_DET_RUNTIME_H */
