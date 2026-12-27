/*
 * runtime/sched/dw8_frame_step_gov.c
 *
 * Integer 1|2 frame-step governor for guest 0x00AB9A90 (D-17 default OFF).
 */
#include "dw8_frame_step_gov.h"

#include <string.h>
#include <stdlib.h>

int dw8_frame_step_gov_env_enabled(void) {
    const char *env = getenv("DW8_FRAME_STEP_GOV");
    if (!env || env[0] == '\0') {
        return 0; /* D-17: strictly OFF by default */
    }
    return (strcmp(env, "1") == 0) ? 1 : 0;
}

int dw8_frame_step_is_cutscene(uint32_t ab9a90, uint32_t abbab8) {
    return (ab9a90 == 2u && abbab8 != 2u) ? 1 : 0;
}

void dw8_frame_step_gov_init(dw8_frame_step_gov_t *g) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->enabled                = (uint8_t)(dw8_frame_step_gov_env_enabled() ? 1u : 0u);
    g->current_step           = 1u;
    g->step_up_threshold_ns   = DW8_FRAME_STEP_DEFAULT_UP_NS;
    g->step_down_threshold_ns = DW8_FRAME_STEP_DEFAULT_DOWN_NS;
    g->step_up_streak_req     = DW8_FRAME_STEP_DEFAULT_UP_STREAK;
    g->step_down_streak_req   = DW8_FRAME_STEP_DEFAULT_DOWN_STREAK;
    g->min_hold_frames        = DW8_FRAME_STEP_DEFAULT_MIN_HOLD;
}

void dw8_frame_step_gov_reset(dw8_frame_step_gov_t *g) {
    if (!g) return;
    g->current_step              = 1u;
    g->slow_streak               = 0u;
    g->fast_streak               = 0u;
    g->hold_remaining            = 0u;
    g->step_up_count             = 0u;
    g->step_down_count           = 0u;
    g->cutscene_protected_frames = 0u;
    g->override_count            = 0u;
}

void dw8_frame_step_gov_set_enabled(dw8_frame_step_gov_t *g, int enabled) {
    if (!g) return;
    g->enabled = enabled ? 1u : 0u;
}

void dw8_frame_step_gov_configure(dw8_frame_step_gov_t *g,
                                  uint64_t step_up_ns,
                                  uint64_t step_down_ns,
                                  uint32_t up_streak_req,
                                  uint32_t down_streak_req,
                                  uint32_t min_hold_frames) {
    if (!g) return;
    if (step_up_ns > 0u)   g->step_up_threshold_ns   = step_up_ns;
    if (step_down_ns > 0u) g->step_down_threshold_ns = step_down_ns;
    if (g->step_down_threshold_ns >= g->step_up_threshold_ns) {
        g->step_down_threshold_ns = (g->step_up_threshold_ns > 1u)
                                        ? (g->step_up_threshold_ns - 1u)
                                        : 1u;
    }
    g->step_up_streak_req   = (up_streak_req > 0u) ? up_streak_req : 1u;
    g->step_down_streak_req = (down_streak_req > 0u) ? down_streak_req : 1u;
    g->min_hold_frames      = min_hold_frames;
}

uint32_t dw8_frame_step_gov_update(dw8_frame_step_gov_t *g,
                                   uint64_t frame_time_ns,
                                   uint32_t cur_ab9a90,
                                   uint32_t cur_abbab8,
                                   int *out_override_valid) {
    if (out_override_valid) {
        *out_override_valid = 0;
    }
    if (!g) {
        return cur_ab9a90;
    }

    /* Protect cutscenes strictly even when governor is enabled. */
    if (dw8_frame_step_is_cutscene(cur_ab9a90, cur_abbab8)) {
        g->cutscene_protected_frames++;
        g->slow_streak = 0u;
        g->fast_streak = 0u;
        return cur_ab9a90;
    }

    if (!g->enabled) {
        return cur_ab9a90;
    }

    /* Only govern valid integer gameplay steps (1 or 2). */
    if (cur_ab9a90 != 1u && cur_ab9a90 != 2u) {
        g->slow_streak = 0u;
        g->fast_streak = 0u;
        return cur_ab9a90;
    }

    if (g->hold_remaining > 0u) {
        g->hold_remaining--;
    }

    if (frame_time_ns >= g->step_up_threshold_ns) {
        if (g->slow_streak < UINT32_MAX) g->slow_streak++;
        g->fast_streak = 0u;
        if (g->current_step == 1u && g->hold_remaining == 0u &&
            g->slow_streak >= g->step_up_streak_req) {
            g->current_step   = 2u;
            g->step_up_count++;
            g->slow_streak    = 0u;
            g->hold_remaining = g->min_hold_frames;
        }
    } else if (frame_time_ns <= g->step_down_threshold_ns) {
        if (g->fast_streak < UINT32_MAX) g->fast_streak++;
        g->slow_streak = 0u;
        if (g->current_step == 2u && g->hold_remaining == 0u &&
            g->fast_streak >= g->step_down_streak_req) {
            g->current_step   = 1u;
            g->step_down_count++;
            g->fast_streak    = 0u;
            g->hold_remaining = g->min_hold_frames;
        }
    } else {
        /* Inside hysteresis deadband: decay streaks cleanly. */
        g->slow_streak = 0u;
        g->fast_streak = 0u;
    }

    if (out_override_valid) {
        *out_override_valid = 1;
    }
    if ((uint32_t)g->current_step != cur_ab9a90) {
        g->override_count++;
    }
    return (uint32_t)g->current_step;
}
