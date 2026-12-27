/*
 * runtime/sched/dw8_frame_step_gov.h
 *
 * Integer 1|2 frame-step governor for guest 0x00AB9A90 (D-17 / M2.7).
 *
 * Default: OFF (DW8_FRAME_STEP_GOV=0 per D-17).
 * Cutscene protection: strictly never overrides when ab9a90 == 2 && abbab8 != 2.
 */
#ifndef DW8_FRAME_STEP_GOV_H
#define DW8_FRAME_STEP_GOV_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_FRAME_STEP_GUEST_ADDR     0x00AB9A90u
#define DW8_FRAME_STEP_CUTSCENE_ADDR  0x00ABBAB8u

#define DW8_FRAME_STEP_DEFAULT_UP_NS       19500000ULL  /* > 19.5 ms -> step 2 */
#define DW8_FRAME_STEP_DEFAULT_DOWN_NS     15500000ULL  /* < 15.5 ms -> step 1 */
#define DW8_FRAME_STEP_DEFAULT_UP_STREAK   4u
#define DW8_FRAME_STEP_DEFAULT_DOWN_STREAK 12u
#define DW8_FRAME_STEP_DEFAULT_MIN_HOLD    15u

typedef struct {
    uint8_t  enabled;
    uint8_t  current_step;             /* 1 or 2 */
    uint8_t  _pad[2];
    uint32_t slow_streak;
    uint32_t fast_streak;
    uint32_t hold_remaining;
    uint64_t step_up_threshold_ns;
    uint64_t step_down_threshold_ns;
    uint32_t step_up_streak_req;
    uint32_t step_down_streak_req;
    uint32_t min_hold_frames;
    uint64_t step_up_count;
    uint64_t step_down_count;
    uint64_t cutscene_protected_frames;
    uint64_t override_count;
} dw8_frame_step_gov_t;

/* Reads DW8_FRAME_STEP_GOV env var; strictly defaults to 0 (OFF per D-17). */
int dw8_frame_step_gov_env_enabled(void);

/* Returns 1 if guest state represents a cutscene (ab9a90 == 2 && abbab8 != 2). */
int dw8_frame_step_is_cutscene(uint32_t ab9a90, uint32_t abbab8);

/* Initialize governor using DW8_FRAME_STEP_GOV (default 0) and default thresholds. */
void dw8_frame_step_gov_init(dw8_frame_step_gov_t *g);

/* Reset dynamic state and counters while preserving enabled flag & thresholds. */
void dw8_frame_step_gov_reset(dw8_frame_step_gov_t *g);

/* Explicitly enable/disable governor (1 = on, 0 = off). */
void dw8_frame_step_gov_set_enabled(dw8_frame_step_gov_t *g, int enabled);

/* Configure hysteresis thresholds for deterministic tuning/testing. */
void dw8_frame_step_gov_configure(dw8_frame_step_gov_t *g,
                                  uint64_t step_up_ns,
                                  uint64_t step_down_ns,
                                  uint32_t up_streak_req,
                                  uint32_t down_streak_req,
                                  uint32_t min_hold_frames);

/*
 * Evaluate one Present boundary.
 * - If disabled, in cutscene (ab9a90==2 && abbab8!=2), or ab9a90 is not 1|2:
 *   returns cur_ab9a90 untouched and sets *out_override_valid = 0 (if non-NULL).
 * - Otherwise returns governed step (1 or 2) and sets *out_override_valid = 1.
 */
uint32_t dw8_frame_step_gov_update(dw8_frame_step_gov_t *g,
                                   uint64_t frame_time_ns,
                                   uint32_t cur_ab9a90,
                                   uint32_t cur_abbab8,
                                   int *out_override_valid);

#ifdef __cplusplus
}
#endif

#endif /* DW8_FRAME_STEP_GOV_H */
