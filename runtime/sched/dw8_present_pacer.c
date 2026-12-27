/*
 * runtime/sched/dw8_present_pacer.c
 *
 * Pure-C anchored presentation pacer with virtual 120 Hz clock for WSL2 sim.
 * Zero ICD / LD_PRELOAD extension faking (RT-05).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "dw8_present_pacer.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static uint64_t default_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t quantize_ceil_ns(uint64_t t_ns, uint64_t period_ns) {
    if (period_ns == 0u) return t_ns;
    const uint64_t rem = t_ns % period_ns;
    if (rem == 0u) return t_ns;
    const uint64_t add = period_ns - rem;
    return (t_ns > UINT64_MAX - add) ? UINT64_MAX : (t_ns + add);
}

static uint64_t abs_diff_u64(uint64_t a, uint64_t b) {
    return (a >= b) ? (a - b) : (b - a);
}

static void recompute_effective_mode(dw8_present_pacer_t *p) {
    if (p->requested_mode == DW8_PACER_MODE_LEGACY) {
        p->effective_mode      = DW8_PACER_MODE_LEGACY;
        p->using_virtual_clock = 0u;
        return;
    }
    if (p->requested_mode == DW8_PACER_MODE_MAILBOX) {
        p->effective_mode      = DW8_PACER_MODE_MAILBOX;
        p->using_virtual_clock = 0u;
        return;
    }
    p->effective_mode = DW8_PACER_MODE_ANCHORED;
    if (p->sim_mode && !p->has_display_timing) {
        p->using_virtual_clock = 1u;
    } else {
        p->using_virtual_clock = 0u;
    }
}

dw8_pacer_mode_t dw8_present_pacer_parse_mode(const char *mode_str) {
    if (!mode_str || mode_str[0] == '\0') {
        return DW8_PACER_MODE_AUTO;
    }
    if (strcasecmp(mode_str, "auto") == 0)     return DW8_PACER_MODE_AUTO;
    if (strcasecmp(mode_str, "anchored") == 0) return DW8_PACER_MODE_ANCHORED;
    if (strcasecmp(mode_str, "legacy") == 0)   return DW8_PACER_MODE_LEGACY;
    if (strcasecmp(mode_str, "mailbox") == 0)  return DW8_PACER_MODE_MAILBOX;
    return DW8_PACER_MODE_AUTO;
}

dw8_pacer_mode_t dw8_present_pacer_env_mode(void) {
    return dw8_present_pacer_parse_mode(getenv("DW8_PACER_MODE"));
}

int dw8_present_pacer_env_sim_mode(void) {
    const char *s = getenv("DW8_Y700_SIM");
    return (s && strcmp(s, "1") == 0) ? 1 : 0;
}

const char *dw8_present_pacer_mode_name(dw8_pacer_mode_t mode) {
    switch (mode) {
    case DW8_PACER_MODE_AUTO:     return "auto";
    case DW8_PACER_MODE_ANCHORED: return "anchored";
    case DW8_PACER_MODE_LEGACY:   return "legacy";
    case DW8_PACER_MODE_MAILBOX:  return "mailbox";
    default:                      return "auto";
    }
}

void dw8_present_pacer_init(dw8_present_pacer_t *p,
                            uint64_t refresh_ns,
                            uint32_t target_n,
                            int has_display_timing,
                            int sim_mode) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->requested_mode     = dw8_present_pacer_env_mode();
    p->has_display_timing = has_display_timing ? 1u : 0u;
    p->sim_mode           = sim_mode ? 1u : 0u;

    recompute_effective_mode(p);

    if (p->using_virtual_clock) {
        p->refresh_ns = refresh_ns ? refresh_ns : DW8_PACER_VIRTUAL_120HZ_NS;
        p->target_n   = target_n ? target_n : 2u;
    } else {
        p->refresh_ns = refresh_ns ? refresh_ns : DW8_PACER_DEFAULT_60HZ_NS;
        p->target_n   = target_n ? target_n : 1u;
    }
}

void dw8_present_pacer_reset(dw8_present_pacer_t *p) {
    if (!p) return;
    p->anchored                 = 0u;
    p->anchor_ns                = 0u;
    p->last_target_ns           = 0u;
    p->last_interval_ns         = 0u;
    p->last_actual_present_ns   = 0u;
    p->last_earliest_present_ns = 0u;
    p->last_present_margin_ns   = 0u;
    p->present_count            = 0u;
    p->past_timing_count        = 0u;
    p->missed_deadlines         = 0u;
    p->resync_count             = 0u;
    p->max_jitter_ns            = 0u;
}

void dw8_present_pacer_set_mode(dw8_present_pacer_t *p, dw8_pacer_mode_t mode) {
    if (!p) return;
    p->requested_mode = mode;
    recompute_effective_mode(p);
    p->anchored = 0u;
}

void dw8_present_pacer_set_clock(dw8_present_pacer_t *p,
                                 dw8_pacer_clock_fn_t fn,
                                 void *user) {
    if (!p) return;
    p->clock_fn   = fn;
    p->clock_user = user;
}

uint64_t dw8_present_pacer_now_ns(const dw8_present_pacer_t *p) {
    if (p && p->clock_fn) {
        return p->clock_fn(p->clock_user);
    }
    return default_monotonic_ns();
}

void dw8_present_pacer_on_past_timing(dw8_present_pacer_t *p,
                                      uint64_t actual_present_time_ns,
                                      uint64_t earliest_present_time_ns,
                                      uint64_t present_margin_ns) {
    if (!p || !p->has_display_timing) return;
    p->last_actual_present_ns   = actual_present_time_ns;
    p->last_earliest_present_ns = earliest_present_time_ns;
    p->last_present_margin_ns   = present_margin_ns;
    p->past_timing_count++;

    if (actual_present_time_ns > 0u) {
        if (p->last_target_ns > 0u) {
            const uint64_t jitter = abs_diff_u64(actual_present_time_ns, p->last_target_ns);
            if (jitter > p->max_jitter_ns) {
                p->max_jitter_ns = jitter;
            }
        }
        p->anchor_ns = actual_present_time_ns;
        p->anchored  = 1u;
    }
}

uint64_t dw8_present_pacer_next_deadline(dw8_present_pacer_t *p, uint64_t now_ns) {
    if (!p) return now_ns;

    p->present_count++;

    if (p->effective_mode == DW8_PACER_MODE_MAILBOX) {
        p->last_interval_ns = 0u;
        p->last_target_ns   = 0u;
        return 0u;
    }
    if (p->effective_mode == DW8_PACER_MODE_LEGACY) {
        p->last_interval_ns = (p->last_target_ns > 0u && now_ns >= p->last_target_ns)
                                  ? (now_ns - p->last_target_ns)
                                  : 0u;
        p->last_target_ns = now_ns;
        return now_ns;
    }

    /* DW8_PACER_MODE_ANCHORED (including virtual 120 Hz clock when sim_mode && !has_display_timing) */
    const uint64_t refresh_ns = p->refresh_ns ? p->refresh_ns : DW8_PACER_VIRTUAL_120HZ_NS;
    const uint64_t n = p->target_n ? (uint64_t)p->target_n : 1u;
    const uint64_t interval_ns = (refresh_ns > UINT64_MAX / n) ? UINT64_MAX : (refresh_ns * n);
    const uint64_t resync_horizon =
        (interval_ns > UINT64_MAX / DW8_PACER_DEFAULT_RESYNC_MULTIPLIER)
            ? UINT64_MAX
            : (interval_ns * DW8_PACER_DEFAULT_RESYNC_MULTIPLIER);

    if (!p->anchored) {
        const uint64_t base = p->using_virtual_clock
                                  ? quantize_ceil_ns(now_ns, refresh_ns)
                                  : now_ns;
        p->anchor_ns        = base;
        p->anchored         = 1u;
        p->last_interval_ns = interval_ns;
        p->last_target_ns   = base;
        return base;
    }

    /* Handle clock going backwards or extreme forward stall (> 4 intervals). */
    if (now_ns > p->anchor_ns && (now_ns - p->anchor_ns) > resync_horizon) {
        const uint64_t base = p->using_virtual_clock
                                  ? quantize_ceil_ns(now_ns, refresh_ns)
                                  : now_ns;
        p->resync_count++;
        p->missed_deadlines++;
        p->anchor_ns        = base;
        p->last_interval_ns = interval_ns;
        p->last_target_ns   = base;
        return base;
    }

    uint64_t candidate = (p->anchor_ns > UINT64_MAX - interval_ns)
                             ? UINT64_MAX
                             : (p->anchor_ns + interval_ns);

    if (candidate <= now_ns) {
        /* Missed deadline: advance by integer multiples of interval_ns to preserve phase lock. */
        const uint64_t late_ns = now_ns - candidate;
        const uint64_t extra_steps = late_ns / interval_ns + 1u;
        const uint64_t advance = (extra_steps > UINT64_MAX / interval_ns)
                                     ? UINT64_MAX
                                     : (extra_steps * interval_ns);
        candidate = (candidate > UINT64_MAX - advance) ? UINT64_MAX : (candidate + advance);
        p->missed_deadlines++;
    }

    const uint64_t prev_target = p->last_target_ns;
    const uint64_t measured_interval = (prev_target > 0u && candidate >= prev_target)
                                           ? (candidate - prev_target)
                                           : interval_ns;
    const uint64_t jitter = abs_diff_u64(measured_interval, interval_ns);
    if (!p->has_display_timing && prev_target > 0u && p->resync_count == 0u &&
        candidate == p->anchor_ns + interval_ns && jitter > p->max_jitter_ns) {
        p->max_jitter_ns = jitter;
    }

    p->anchor_ns        = candidate;
    p->last_interval_ns = measured_interval;
    p->last_target_ns   = candidate;
    return candidate;
}

uint64_t dw8_present_pacer_step(dw8_present_pacer_t *p) {
    return dw8_present_pacer_next_deadline(p, dw8_present_pacer_now_ns(p));
}
