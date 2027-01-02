/*
 * runtime/debug/dw8_bug_bundle.h
 *
 * Day-1 in-game L3+R3 human blackbox BugBundle packer (Layer 0: dw8_debug_obs).
 *
 * Architectural Invariants (B-01 / M-01 / RT-C08):
 *   1. Pure C11, compiled WITHOUT -ffixed-x28.
 *   2. ZERO upward header includes (only pure C function-pointer callback slots
 *      for optional render pass bisection and stub-hit summaries).
 *   3. Lock-free 600-frame (10s @ 60Hz) pad input ring + rising-edge L3+R3
 *      chord trigger with debounce cooldown.
 *   4. Atomic < 300 ms snapshot directory creation (<diag_dir>/bug_<ts>/)
 *      bracketed by DW8_WD_EXEMPT_BUG_BUNDLE (hard cap 3s), emitting the exact
 *      bundle schema ingested by `aot_harness.py --ingest-bug`.
 */
#ifndef DW8_BUG_BUNDLE_H
#define DW8_BUG_BUNDLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_BUG_PAD_TRACE_MAGIC   0x31444150u /* "PAD1" */
#define DW8_BUG_PAD_TRACE_VERSION 1u
#define DW8_BUG_PAD_TRACE_FRAMES  600u        /* 10s @ 60Hz */

/* XInput-compatible thumbstick click bitmasks matching sdl_input_backend */
#define DW8_BUG_XBTN_L3           0x0040u
#define DW8_BUG_XBTN_R3           0x0080u
#define DW8_BUG_XBTN_L3_R3        (DW8_BUG_XBTN_L3 | DW8_BUG_XBTN_R3)

typedef struct {
    uint32_t magic;        /* DW8_BUG_PAD_TRACE_MAGIC ("PAD1") */
    uint32_t version;      /* DW8_BUG_PAD_TRACE_VERSION (1) */
    uint32_t frame_count;  /* chronological frames following header (<= 600) */
    uint32_t frame_bytes;  /* sizeof(dw8_bug_pad_frame_t) == 32 */
} dw8_bug_pad_trace_hdr_t;

typedef struct {
    uint64_t ts_mono_ns;
    uint32_t seq;
    uint32_t xbtns;
    int16_t  lx;
    int16_t  ly;
    int16_t  rx;
    int16_t  ry;
    int16_t  lt;
    int16_t  rt;
    uint32_t pov;
} dw8_bug_pad_frame_t;

#ifdef __cplusplus
static_assert(sizeof(dw8_bug_pad_trace_hdr_t) == 16u, "pad trace header must be 16 B");
static_assert(sizeof(dw8_bug_pad_frame_t) == 32u, "pad trace frame must be 32 B");
#else
_Static_assert(sizeof(dw8_bug_pad_trace_hdr_t) == 16u, "pad trace header must be 16 B");
_Static_assert(sizeof(dw8_bug_pad_frame_t) == 32u, "pad trace frame must be 32 B");
#endif

/* Optional upper-layer callback slots (B-01: zero upward header coupling).
 * Return 0 when data was written, non-zero when skipped/unavailable. */
typedef int (*dw8_bug_bundle_frame_bisect_fn)(const char *out_bisect_dir);
typedef int (*dw8_bug_bundle_stub_summary_fn)(char *out_json_buf, size_t buf_cap);

int      dw8_bug_bundle_init(const char *diag_dir);
void     dw8_bug_bundle_shutdown(void);
void     dw8_bug_bundle_set_save_dir(const char *save_dir);
void     dw8_bug_bundle_set_cooldown_ms(uint32_t cooldown_ms);

void     dw8_bug_bundle_register_frame_bisect_cb(dw8_bug_bundle_frame_bisect_fn cb,
                                                 int callee_uses_fixed_x28);
void     dw8_bug_bundle_register_stub_summary_cb(dw8_bug_bundle_stub_summary_fn cb,
                                                 int callee_uses_fixed_x28);

/* Called per pad-0 sample via weak symbol hook from sdl_input_backend.c */
void     dw8_bug_bundle_record_pad_frame(uint32_t xbtns,
                                         int16_t lx, int16_t ly,
                                         int16_t rx, int16_t ry,
                                         int16_t lt, int16_t rt,
                                         uint32_t pov);

/* Immediate atomic BugBundle capture -> writes final path to out_bundle_dir */
int      dw8_bug_bundle_capture(const char *category,
                                const char *note,
                                char *out_bundle_dir,
                                size_t out_cap);

uint32_t dw8_bug_bundle_get_capture_count(void);
int      dw8_bug_bundle_get_last_dir(char *out_buf, size_t out_cap);

/* Synthetic test trigger strictly gated by DW8_TEST_AUTOMATION (RT-C08: 0 on Android Release) */
int      dw8_bug_bundle_trigger_for_test(const char *category,
                                         const char *note,
                                         char *out_bundle_dir,
                                         size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* DW8_BUG_BUNDLE_H */
