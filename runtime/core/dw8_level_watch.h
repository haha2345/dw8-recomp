/*
 * runtime/core/dw8_level_watch.h
 *
 * Level-transition detector with >= 30 consecutive LOADING_OR_PREP frame
 * debounce and world_va change gating (P1-19 / M2.8).
 * Controlled by environment toggle DW8_LEVEL_RECLAIM (default: 1).
 */
#ifndef DW8_LEVEL_WATCH_H
#define DW8_LEVEL_WATCH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_LEVEL_WATCH_DEFAULT_DEBOUNCE 30u

typedef enum {
    DW8_LEVEL_STATE_IDLE            = 0,
    DW8_LEVEL_STATE_ACTIVE          = 1,
    DW8_LEVEL_STATE_LOADING_OR_PREP = 2
} dw8_level_watch_state_t;

typedef void (*dw8_level_reclaim_cb_t)(uint32_t old_world_va,
                                       uint32_t new_world_va,
                                       void *user);

typedef struct {
    uint32_t               state;
    uint32_t               debounce_frames;
    uint32_t               loading_streak;
    uint32_t               last_world_va;
    uint32_t               pending_old_world_va;
    uint32_t               reclaim_count;
    uint8_t                has_seen_world;
    uint8_t                reclaim_armed;
    uint8_t                reclaim_fired_this_load;
    uint8_t                enabled;
    dw8_level_reclaim_cb_t on_reclaim;
    void                  *user;
} dw8_level_watch_t;

/* Reads DW8_LEVEL_RECLAIM env var (defaults to 1; returns 0 only if "0"). */
int dw8_level_watch_env_enabled(void);

/* Initialize state machine using DW8_LEVEL_RECLAIM and default debounce (30). */
void dw8_level_watch_init(dw8_level_watch_t *w,
                          dw8_level_reclaim_cb_t on_reclaim,
                          void *user);

/* Reset counters/state while preserving callback, user, debounce, and enabled. */
void dw8_level_watch_reset(dw8_level_watch_t *w);

/* Explicit override helpers for deterministic unit testing and runtime toggles. */
void dw8_level_watch_set_enabled(dw8_level_watch_t *w, int enabled);
void dw8_level_watch_set_debounce(dw8_level_watch_t *w, uint32_t frames);

/*
 * Advance the watcher by one frame.
 * Returns 1 if on_reclaim fired on this tick, 0 otherwise.
 */
int dw8_level_watch_tick(dw8_level_watch_t *w,
                         int is_loading_or_prep,
                         uint32_t world_va);

/*
 * Global async level-transition reclaim helper (P1-19 / RT-10).
 * Schedules dw8_mem_on_level_transition() on a background thread under
 * DW8_WD_EXEMPT_MEM_RECLAIM (1u << 7, 5 s hard cap). Respects DW8_LEVEL_RECLAIM.
 */
int      dw8_level_watch_on_frame(int is_loading_or_prep, uint32_t world_va);
void     dw8_level_watch_trigger_async_reclaim(uint32_t old_world_va, uint32_t new_world_va, void *user);
void     dw8_level_watch_wait_reclaim_idle(void);
void     dw8_level_watch_global_reset(void);
uint64_t dw8_level_watch_get_async_reclaim_count(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_LEVEL_WATCH_H */
