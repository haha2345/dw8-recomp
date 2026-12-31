/*
 * runtime/sched/dw8_present_pacer.h
 *
 * Frame presentation pacer with anchored PastPresentationTimingGOOGLE feedback
 * and pure-C virtual 120 Hz monotonic clock for WSL2 simulation (RT-05 / M2.7).
 *
 * Environment variable:
 *   DW8_PACER_MODE = auto | anchored | legacy | mailbox   (default: auto)
 */
#ifndef DW8_PRESENT_PACER_H
#define DW8_PRESENT_PACER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_PACER_VIRTUAL_120HZ_NS 8333333ULL   /* 1 / 120 s (8.333 ms) */
#define DW8_PACER_DEFAULT_60HZ_NS  16666667ULL  /* 1 / 60 s  (16.667 ms) */
#define DW8_PACER_DEFAULT_RESYNC_MULTIPLIER 4u

typedef enum {
    DW8_PACER_MODE_AUTO     = 0,
    DW8_PACER_MODE_ANCHORED = 1,
    DW8_PACER_MODE_LEGACY   = 2,
    DW8_PACER_MODE_MAILBOX  = 3
} dw8_pacer_mode_t;

typedef uint64_t (*dw8_pacer_clock_fn_t)(void *user);

typedef struct {
    dw8_pacer_mode_t     requested_mode;
    dw8_pacer_mode_t     effective_mode;
    uint64_t             refresh_ns;
    uint32_t             target_n;             /* Multiple of refresh_ns (e.g. 2 for 60 FPS @ 120 Hz) */
    uint8_t              has_display_timing;
    uint8_t              sim_mode;
    uint8_t              using_virtual_clock;  /* 1 when sim_mode && !has_display_timing */
    uint8_t              anchored;
    uint64_t             anchor_ns;
    uint64_t             last_target_ns;
    uint64_t             last_interval_ns;
    uint64_t             last_actual_present_ns;
    uint64_t             last_earliest_present_ns;
    uint64_t             last_present_margin_ns;
    uint64_t             present_count;
    uint64_t             past_timing_count;
    uint64_t             missed_deadlines;
    uint64_t             resync_count;
    uint64_t             max_jitter_ns;
    dw8_pacer_clock_fn_t clock_fn;
    void                *clock_user;
} dw8_present_pacer_t;

/* Mode parsing and stringification. */
dw8_pacer_mode_t dw8_present_pacer_parse_mode(const char *mode_str);
dw8_pacer_mode_t dw8_present_pacer_env_mode(void);
const char      *dw8_present_pacer_mode_name(dw8_pacer_mode_t mode);

/* Legacy stub (returns 0; y700_sim retired). */
int dw8_present_pacer_env_sim_mode(void);

/*
 * Initialize pacer using DW8_PACER_MODE.
 * If refresh_ns == 0: uses 8,333,333 ns in virtual 120 Hz mode, else 16,666,667 ns.
 * If target_n == 0: uses 2 in virtual 120 Hz mode, else 1.
 */
void dw8_present_pacer_init(dw8_present_pacer_t *p,
                            uint64_t refresh_ns,
                            uint32_t target_n,
                            int has_display_timing,
                            int sim_mode);

/* Reset dynamic anchor and counters while preserving configuration & clock hook. */
void dw8_present_pacer_reset(dw8_present_pacer_t *p);

/* Override pacing mode and recompute effective mode / virtual clock flag. */
void dw8_present_pacer_set_mode(dw8_present_pacer_t *p, dw8_pacer_mode_t mode);

/* Inject a monotonic clock function (pass NULL to use CLOCK_MONOTONIC). */
void dw8_present_pacer_set_clock(dw8_present_pacer_t *p,
                                 dw8_pacer_clock_fn_t fn,
                                 void *user);

/* Query current monotonic time (or injected virtual clock). */
uint64_t dw8_present_pacer_now_ns(const dw8_present_pacer_t *p);

/* Feed real PastPresentationTimingGOOGLE feedback to keep anchor phase-locked. */
void dw8_present_pacer_on_past_timing(dw8_present_pacer_t *p,
                                      uint64_t actual_present_time_ns,
                                      uint64_t earliest_present_time_ns,
                                      uint64_t present_margin_ns);

/*
 * Compute target desiredPresentTime for the next frame given current monotonic now_ns.
 * Returns 0 in MAILBOX mode (present immediately without pacing).
 * Returns now_ns in LEGACY mode.
 */
uint64_t dw8_present_pacer_next_deadline(dw8_present_pacer_t *p, uint64_t now_ns);

/* Convenience helper calling dw8_present_pacer_next_deadline with current clock. */
uint64_t dw8_present_pacer_step(dw8_present_pacer_t *p);

#ifdef __cplusplus
}
#endif

#endif /* DW8_PRESENT_PACER_H */
