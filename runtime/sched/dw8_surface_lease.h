/*
 * runtime/sched/dw8_surface_lease.h
 *
 * Cross-platform reference-counted surface window lease & retirement queue.
 * Zero Android NDK header dependency so Host tests link production code directly.
 *
 * Lock ordering invariant (strict single direction):
 *   g_surface_mutex -> g_state_mutex
 *
 * State machine:
 *   UNBOUND -> BOUND_ACTIVE -> RETIRING -> (UNBOUND | BOUND_ACTIVE) -> DESTROYED
 *
 * Env flags:
 *   DW8_SURFACE_LEASE_LEGACY=1  Skip bounded 15 ms drain wait on detach (default 0).
 */
#ifndef DW8_SURFACE_LEASE_H
#define DW8_SURFACE_LEASE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dw8_surface_lease_ops {
    void (*acquire)(void *win); /* Android: ANativeWindow_acquire; Host: atomic refcount++ */
    void (*release)(void *win); /* Android: ANativeWindow_release; Host: atomic refcount-- */
} dw8_surface_lease_ops_t;

typedef struct dw8_window_lease {
    void     *win;        /* Retained native window handle */
    uint32_t  generation; /* Snapshot of bound generation at acquire time */
    int       valid;      /* 1 iff lease holds a live reference (+ active_presents for present) */
} dw8_window_lease_t;

typedef struct dw8_retired_window {
    void     *old_win;     /* Detached window awaiting ref_count==0 && active_presents==0 */
    uint32_t  retired_gen; /* Generation assigned when this window was detached */
} dw8_retired_window_t;

typedef enum dw8_surface_lease_state {
    DW8_SURFACE_STATE_UNBOUND      = 0,
    DW8_SURFACE_STATE_BOUND_ACTIVE = 1,
    DW8_SURFACE_STATE_RETIRING     = 2,
    DW8_SURFACE_STATE_DESTROYED    = 3
} dw8_surface_lease_state_t;

void     dw8_surface_lease_init(dw8_surface_lease_ops_t ops);
int      dw8_surface_lease_set_window(void *new_win, uint32_t width, uint32_t height,
                                      uint32_t *out_gen, double *out_drain_ms);
void     dw8_surface_lease_set_app_paused(int paused);
void     dw8_surface_lease_destroy_all(void);
void     dw8_surface_lease_pump_retired(void);

int      dw8_android_acquire_native_window(dw8_window_lease_t *out_lease);
void     dw8_android_release_native_window(dw8_window_lease_t *lease);
int      dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease);
void     dw8_android_release_window_after_present(dw8_window_lease_t *lease);

/* Strictly: gen != active_bound_gen || active_bound_gen == 0 */
int      dw8_android_is_surface_gen_stale(uint32_t gen);
uint32_t dw8_android_get_active_bound_gen(void);
int      dw8_android_get_leased_window_size(uint32_t *out_w, uint32_t *out_h);

/* Read-only observability helpers for unit tests & diagnostics */
dw8_surface_lease_state_t dw8_surface_lease_get_state(void);
uint32_t                  dw8_surface_lease_get_retired_count(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_SURFACE_LEASE_H */
