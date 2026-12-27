/*
 * runtime/sched/dw8_surface_lease.c
 *
 * Cross-platform reference-counted surface lease & deferred retirement queue.
 * Implements the 4-state machine (UNBOUND, BOUND_ACTIVE, RETIRING, DESTROYED)
 * with strict single lock ordering (g_surface_mutex -> g_state_mutex),
 * bounded 15 ms drain wait, and callback invocation strictly outside locks.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "dw8_surface_lease.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DW8_SURFACE_DRAIN_TIMEOUT_NS    15000000LL /* 15 ms bounded drain */
#define DW8_SURFACE_PRESENT_WAIT_NS     15000000LL /* 15 ms bounded wait for surface ready */
#define DW8_SURFACE_RETIRED_INIT_CAP    64u

typedef struct retired_entry {
    dw8_retired_window_t info;            /* old_win, retired_gen */
    uint32_t             bound_gen;       /* Generation while active (for matching leases) */
    uint32_t             ref_count;       /* Live acquire_native_window leases */
    uint32_t             active_presents; /* Live acquire_window_for_present leases */
} retired_entry_t;

static pthread_mutex_t g_surface_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_mutex   = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_cv_once       = PTHREAD_ONCE_INIT;
static pthread_cond_t  g_surface_cv;
static int             g_cv_use_monotonic = 0;

static dw8_surface_lease_ops_t   g_ops = { NULL, NULL };
static dw8_surface_lease_state_t g_state = DW8_SURFACE_STATE_UNBOUND;
static int                       g_legacy_mode = 0;

static void     *g_active_win = NULL;
static uint32_t  g_active_bound_gen = 0u;
static uint32_t  g_surface_generation = 0u;
static uint32_t  g_active_width = 0u;
static uint32_t  g_active_height = 0u;
static uint32_t  g_active_ref_count = 0u;
static uint32_t  g_active_presents = 0u;
static uint32_t  g_total_ref_count = 0u;
static uint32_t  g_total_active_presents = 0u;
static int       g_surface_ready = 0;
static int       g_app_paused = 0;
static int       g_stop_requested = 0;

static retired_entry_t *g_retired = NULL;
static uint32_t         g_retired_count = 0u;
static uint32_t         g_retired_cap = 0u;

static void init_surface_cv(void) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
#if defined(_POSIX_MONOTONIC_CLOCK) && !defined(__APPLE__)
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) {
            g_cv_use_monotonic = 1;
        }
#endif
        (void)pthread_cond_init(&g_surface_cv, &attr);
        (void)pthread_condattr_destroy(&attr);
    } else {
        (void)pthread_cond_init(&g_surface_cv, NULL);
    }
}

static uint64_t now_ns_monotonic(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static struct timespec deadline_from_now(int64_t delta_ns) {
    struct timespec ts;
    clockid_t clk = g_cv_use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    if (clock_gettime(clk, &ts) != 0) {
        ts.tv_sec = 0;
        ts.tv_nsec = 0;
        return ts;
    }
    int64_t total_ns = (int64_t)ts.tv_nsec + delta_ns;
    ts.tv_sec += (time_t)(total_ns / 1000000000LL);
    total_ns %= 1000000000LL;
    if (total_ns < 0) {
        total_ns += 1000000000LL;
        ts.tv_sec -= 1;
    }
    ts.tv_nsec = (long)total_ns;
    return ts;
}

static uint32_t next_nonzero_gen_locked(void) {
    uint32_t g = ++g_surface_generation;
    if (g == 0u) {
        g = ++g_surface_generation;
    }
    return g;
}

static void noop_acquire(void *win) { (void)win; }
static void noop_release(void *win) { (void)win; }

static int retired_push_locked(void *old_win, uint32_t retired_gen,
                               uint32_t bound_gen, uint32_t ref_count,
                               uint32_t active_presents) {
    if (g_retired_count == g_retired_cap) {
        uint32_t new_cap = (g_retired_cap == 0u) ? DW8_SURFACE_RETIRED_INIT_CAP : (g_retired_cap * 2u);
        retired_entry_t *grown = (retired_entry_t *)realloc(g_retired, (size_t)new_cap * sizeof(retired_entry_t));
        if (!grown) {
            return -1;
        }
        g_retired = grown;
        g_retired_cap = new_cap;
    }
    retired_entry_t *e = &g_retired[g_retired_count++];
    e->info.old_win     = old_win;
    e->info.retired_gen = retired_gen;
    e->bound_gen        = bound_gen;
    e->ref_count        = ref_count;
    e->active_presents  = active_presents;
    return 0;
}

/* Caller MUST hold both g_surface_mutex and g_state_mutex. */
static uint32_t collect_reclaimable_locked(void **out_wins, uint32_t max_out) {
    uint32_t collected = 0u;
    uint32_t write_idx = 0u;
    for (uint32_t i = 0u; i < g_retired_count; ++i) {
        retired_entry_t *e = &g_retired[i];
        if (e->ref_count == 0u && e->active_presents == 0u && collected < max_out) {
            out_wins[collected++] = e->info.old_win;
        } else {
            if (write_idx != i) {
                g_retired[write_idx] = *e;
            }
            write_idx++;
        }
    }
    g_retired_count = write_idx;
    if (g_state == DW8_SURFACE_STATE_RETIRING && g_retired_count == 0u && g_active_win == NULL) {
        g_state = DW8_SURFACE_STATE_UNBOUND;
    }
    return collected;
}

static void release_win_list(void (*rel_fn)(void *), void **wins, uint32_t count) {
    if (!rel_fn || count == 0u) return;
    for (uint32_t i = 0u; i < count; ++i) {
        if (wins[i]) {
            rel_fn(wins[i]);
        }
    }
}

static void pump_retired_drain_all_outside_locks(void (*rel_fn)(void *)) {
    for (;;) {
        void *batch[32];
        uint32_t n = 0u;
        pthread_mutex_lock(&g_surface_mutex);
        pthread_mutex_lock(&g_state_mutex);
        n = collect_reclaimable_locked(batch, 32u);
        pthread_mutex_unlock(&g_state_mutex);
        pthread_mutex_unlock(&g_surface_mutex);
        if (n == 0u) break;
        release_win_list(rel_fn, batch, n);
    }
}

void dw8_surface_lease_init(dw8_surface_lease_ops_t ops) {
    (void)pthread_once(&g_cv_once, init_surface_cv);

    const char *legacy_env = getenv("DW8_SURFACE_LEASE_LEGACY");
    int legacy = (legacy_env && legacy_env[0] == '1' && legacy_env[1] == '\0') ? 1 : 0;

    void *old_active = NULL;
    void (*old_rel)(void *) = NULL;
    retired_entry_t *old_retired = NULL;
    uint32_t old_retired_count = 0u;

    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);

    old_rel = g_ops.release;
    old_active = g_active_win;
    old_retired = g_retired;
    old_retired_count = g_retired_count;

    g_ops.acquire = ops.acquire ? ops.acquire : noop_acquire;
    g_ops.release = ops.release ? ops.release : noop_release;
    g_legacy_mode = legacy;

    g_state = DW8_SURFACE_STATE_UNBOUND;
    g_active_win = NULL;
    g_active_bound_gen = 0u;
    g_surface_generation = 0u;
    g_active_width = 0u;
    g_active_height = 0u;
    g_active_ref_count = 0u;
    g_active_presents = 0u;
    g_total_ref_count = 0u;
    g_total_active_presents = 0u;
    g_surface_ready = 0;
    g_app_paused = 0;
    g_stop_requested = 0;
    g_retired = NULL;
    g_retired_count = 0u;
    g_retired_cap = 0u;

    pthread_mutex_unlock(&g_state_mutex);
    pthread_cond_broadcast(&g_surface_cv);
    pthread_mutex_unlock(&g_surface_mutex);

    if (old_rel) {
        if (old_active) old_rel(old_active);
        for (uint32_t i = 0u; i < old_retired_count; ++i) {
            if (old_retired[i].info.old_win) {
                old_rel(old_retired[i].info.old_win);
            }
        }
    }
    free(old_retired);
}

int dw8_surface_lease_set_window(void *new_win, uint32_t width, uint32_t height,
                                 uint32_t *out_gen, double *out_drain_ms) {
    (void)pthread_once(&g_cv_once, init_surface_cv);
    if (out_gen) *out_gen = 0u;
    if (out_drain_ms) *out_drain_ms = 0.0;

    uint64_t t_start = now_ns_monotonic();
    double drain_ms = 0.0;
    void *reclaim_batch[32];
    uint32_t reclaim_count = 0u;
    void (*rel_fn)(void *) = NULL;
    void (*acq_fn)(void *) = NULL;
    int result = 0;
    uint32_t assigned_gen = 0u;
    int need_more_pump = 0;

    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);

    if (g_state == DW8_SURFACE_STATE_DESTROYED || g_stop_requested) {
        pthread_mutex_unlock(&g_state_mutex);
        pthread_mutex_unlock(&g_surface_mutex);
        return 0;
    }

    rel_fn = g_ops.release ? g_ops.release : noop_release;
    acq_fn = g_ops.acquire ? g_ops.acquire : noop_acquire;

    /* Same live window handle: update size in place without retiring */
    if (new_win != NULL && new_win == g_active_win) {
        g_active_width = width;
        g_active_height = height;
        g_surface_ready = 1;
        assigned_gen = g_active_bound_gen;
        result = 1;
        pthread_mutex_unlock(&g_state_mutex);
        pthread_cond_broadcast(&g_surface_cv);
        pthread_mutex_unlock(&g_surface_mutex);
        if (out_gen) *out_gen = assigned_gen;
        if (out_drain_ms) *out_drain_ms = 0.0;
        return 1;
    }

    /* Detach currently active window (if any) into retired queue */
    if (g_active_win != NULL) {
        void *old_win = g_active_win;
        uint32_t old_bound_gen = g_active_bound_gen;
        uint32_t old_refs = g_active_ref_count;
        uint32_t old_pres = g_active_presents;
        uint32_t retired_gen = next_nonzero_gen_locked();

        g_surface_ready = 0;
        g_active_win = NULL;
        g_active_bound_gen = 0u;
        g_active_width = 0u;
        g_active_height = 0u;
        g_active_ref_count = 0u;
        g_active_presents = 0u;
        g_state = DW8_SURFACE_STATE_RETIRING;

        if (retired_push_locked(old_win, retired_gen, old_bound_gen, old_refs, old_pres) != 0) {
            /* Extremely rare OOM fallback: only release if unreferenced */
            if (old_refs == 0u && old_pres == 0u && reclaim_count < 32u) {
                reclaim_batch[reclaim_count++] = old_win;
            }
        }

        /* Bounded 15 ms drain wait for in-flight presents unless LEGACY mode */
        if (!g_legacy_mode && g_total_active_presents > 0u) {
            struct timespec deadline = deadline_from_now(DW8_SURFACE_DRAIN_TIMEOUT_NS);
            pthread_mutex_unlock(&g_state_mutex);
            pthread_cond_broadcast(&g_surface_cv);
            while (1) {
                pthread_mutex_lock(&g_state_mutex);
                uint32_t inflight = g_total_active_presents;
                int destroyed = (g_state == DW8_SURFACE_STATE_DESTROYED || g_stop_requested);
                pthread_mutex_unlock(&g_state_mutex);
                if (inflight == 0u || destroyed) break;
                int rc = pthread_cond_timedwait(&g_surface_cv, &g_surface_mutex, &deadline);
                if (rc == ETIMEDOUT) break;
            }
            pthread_mutex_lock(&g_state_mutex);
        } else {
            pthread_cond_broadcast(&g_surface_cv);
        }

        uint64_t t_after_drain = now_ns_monotonic();
        if (t_after_drain >= t_start) {
            drain_ms = (double)(t_after_drain - t_start) / 1000000.0;
        }
    }

    /* Check if destroy_all ran during drain wait */
    if (g_state == DW8_SURFACE_STATE_DESTROYED || g_stop_requested) {
        reclaim_count += collect_reclaimable_locked(reclaim_batch + reclaim_count,
                                                    32u - reclaim_count);
        need_more_pump = (g_retired_count > 0u);
        pthread_mutex_unlock(&g_state_mutex);
        pthread_mutex_unlock(&g_surface_mutex);
        release_win_list(rel_fn, reclaim_batch, reclaim_count);
        if (need_more_pump) pump_retired_drain_all_outside_locks(rel_fn);
        if (out_drain_ms) *out_drain_ms = drain_ms;
        return 0;
    }

    /* Bind new window if non-null */
    if (new_win != NULL) {
        assigned_gen = next_nonzero_gen_locked();
        acq_fn(new_win);
        g_active_win = new_win;
        g_active_bound_gen = assigned_gen;
        g_active_width = width;
        g_active_height = height;
        g_active_ref_count = 0u;
        g_active_presents = 0u;
        g_surface_ready = 1;
        g_state = DW8_SURFACE_STATE_BOUND_ACTIVE;
        result = 1;
    } else {
        result = 1;
    }

    reclaim_count += collect_reclaimable_locked(reclaim_batch + reclaim_count,
                                                32u - reclaim_count);
    need_more_pump = (g_retired_count > 0u);

    pthread_mutex_unlock(&g_state_mutex);
    pthread_cond_broadcast(&g_surface_cv);
    pthread_mutex_unlock(&g_surface_mutex);

    release_win_list(rel_fn, reclaim_batch, reclaim_count);
    if (need_more_pump) {
        pump_retired_drain_all_outside_locks(rel_fn);
    }

    if (out_gen) *out_gen = assigned_gen;
    if (out_drain_ms) *out_drain_ms = drain_ms;
    return result;
}

void dw8_surface_lease_set_app_paused(int paused) {
    (void)pthread_once(&g_cv_once, init_surface_cv);
    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);
    g_app_paused = paused ? 1 : 0;
    pthread_mutex_unlock(&g_state_mutex);
    pthread_cond_broadcast(&g_surface_cv);
    pthread_mutex_unlock(&g_surface_mutex);
}

void dw8_surface_lease_pump_retired(void) {
    void (*rel_fn)(void *) = NULL;
    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);
    rel_fn = g_ops.release ? g_ops.release : noop_release;
    pthread_mutex_unlock(&g_state_mutex);
    pthread_mutex_unlock(&g_surface_mutex);
    pump_retired_drain_all_outside_locks(rel_fn);
}

void dw8_surface_lease_destroy_all(void) {
    (void)pthread_once(&g_cv_once, init_surface_cv);
    void (*rel_fn)(void *) = NULL;
    void *reclaim_batch[32];
    uint32_t reclaim_count = 0u;
    int need_more_pump = 0;

    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);

    rel_fn = g_ops.release ? g_ops.release : noop_release;
    g_stop_requested = 1;
    g_surface_ready = 0;
    g_state = DW8_SURFACE_STATE_DESTROYED;

    if (g_active_win != NULL) {
        void *old_win = g_active_win;
        uint32_t old_bound_gen = g_active_bound_gen;
        uint32_t old_refs = g_active_ref_count;
        uint32_t old_pres = g_active_presents;
        uint32_t retired_gen = next_nonzero_gen_locked();

        g_active_win = NULL;
        g_active_bound_gen = 0u;
        g_active_width = 0u;
        g_active_height = 0u;
        g_active_ref_count = 0u;
        g_active_presents = 0u;

        if (retired_push_locked(old_win, retired_gen, old_bound_gen, old_refs, old_pres) != 0) {
            if (old_refs == 0u && old_pres == 0u && reclaim_count < 32u) {
                reclaim_batch[reclaim_count++] = old_win;
            }
        }
    } else {
        g_active_bound_gen = 0u;
    }

    if (g_total_active_presents > 0u || g_total_ref_count > 0u) {
        struct timespec deadline = deadline_from_now(DW8_SURFACE_DRAIN_TIMEOUT_NS);
        pthread_mutex_unlock(&g_state_mutex);
        pthread_cond_broadcast(&g_surface_cv);
        while (1) {
            pthread_mutex_lock(&g_state_mutex);
            uint32_t remaining = g_total_active_presents + g_total_ref_count;
            pthread_mutex_unlock(&g_state_mutex);
            if (remaining == 0u) break;
            int rc = pthread_cond_timedwait(&g_surface_cv, &g_surface_mutex, &deadline);
            if (rc == ETIMEDOUT) break;
        }
        pthread_mutex_lock(&g_state_mutex);
    }

    reclaim_count += collect_reclaimable_locked(reclaim_batch + reclaim_count,
                                                32u - reclaim_count);
    need_more_pump = (g_retired_count > 0u);
    if (g_retired_count == 0u && g_retired != NULL) {
        free(g_retired);
        g_retired = NULL;
        g_retired_cap = 0u;
    }

    pthread_mutex_unlock(&g_state_mutex);
    pthread_cond_broadcast(&g_surface_cv);
    pthread_mutex_unlock(&g_surface_mutex);

    release_win_list(rel_fn, reclaim_batch, reclaim_count);
    if (need_more_pump) {
        pump_retired_drain_all_outside_locks(rel_fn);
    }
}

int dw8_android_acquire_native_window(dw8_window_lease_t *out_lease) {
    if (!out_lease) return 0;
    out_lease->win = NULL;
    out_lease->generation = 0u;
    out_lease->valid = 0;

    void *win = NULL;
    uint32_t gen = 0u;
    void (*acq_fn)(void *) = NULL;

    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);
    if (g_state == DW8_SURFACE_STATE_BOUND_ACTIVE &&
        g_surface_ready && !g_app_paused && !g_stop_requested &&
        g_active_win != NULL && g_active_bound_gen != 0u) {
        win = g_active_win;
        gen = g_active_bound_gen;
        g_active_ref_count++;
        g_total_ref_count++;
        acq_fn = g_ops.acquire ? g_ops.acquire : noop_acquire;
    }
    pthread_mutex_unlock(&g_state_mutex);
    if (win && acq_fn) {
        acq_fn(win);
        out_lease->win = win;
        out_lease->generation = gen;
        out_lease->valid = 1;
    }
    pthread_mutex_unlock(&g_surface_mutex);
    return (win != NULL) ? 1 : 0;
}

static void release_lease_common(dw8_window_lease_t *lease, int is_present) {
    if (!lease || !lease->valid || !lease->win) return;

    void *leased_win = lease->win;
    uint32_t lease_gen = lease->generation;
    lease->win = NULL;
    lease->generation = 0u;
    lease->valid = 0;

    void (*rel_fn)(void *) = NULL;
    void *reclaim_batch[32];
    uint32_t reclaim_count = 0u;
    int need_broadcast = 0;
    int need_more_pump = 0;

    pthread_mutex_lock(&g_surface_mutex);
    pthread_mutex_lock(&g_state_mutex);

    rel_fn = g_ops.release ? g_ops.release : noop_release;

    if (lease_gen == g_active_bound_gen && g_active_win == leased_win) {
        if (is_present) {
            if (g_active_presents > 0u) g_active_presents--;
            if (g_total_active_presents > 0u) g_total_active_presents--;
            if (g_active_presents == 0u || g_total_active_presents == 0u) need_broadcast = 1;
        } else {
            if (g_active_ref_count > 0u) g_active_ref_count--;
            if (g_total_ref_count > 0u) g_total_ref_count--;
            if (g_total_ref_count == 0u) need_broadcast = 1;
        }
    } else {
        for (uint32_t i = 0u; i < g_retired_count; ++i) {
            if (g_retired[i].bound_gen == lease_gen &&
                g_retired[i].info.old_win == leased_win) {
                if (is_present) {
                    if (g_retired[i].active_presents > 0u) g_retired[i].active_presents--;
                    if (g_total_active_presents > 0u) g_total_active_presents--;
                    if (g_total_active_presents == 0u) need_broadcast = 1;
                } else {
                    if (g_retired[i].ref_count > 0u) g_retired[i].ref_count--;
                    if (g_total_ref_count > 0u) g_total_ref_count--;
                    if (g_total_ref_count == 0u) need_broadcast = 1;
                }
                break;
            }
        }
    }

    reclaim_count = collect_reclaimable_locked(reclaim_batch, 32u);
    need_more_pump = (g_retired_count > 0u && g_state == DW8_SURFACE_STATE_DESTROYED);
    if (g_state == DW8_SURFACE_STATE_DESTROYED && g_retired_count == 0u && g_retired != NULL) {
        free(g_retired);
        g_retired = NULL;
        g_retired_cap = 0u;
    }

    pthread_mutex_unlock(&g_state_mutex);
    if (need_broadcast) {
        pthread_cond_broadcast(&g_surface_cv);
    }
    pthread_mutex_unlock(&g_surface_mutex);

    /* Release caller's lease ref FIRST, then retired owner refs, strictly outside locks */
    if (rel_fn) {
        rel_fn(leased_win);
        release_win_list(rel_fn, reclaim_batch, reclaim_count);
    }
    if (need_more_pump) {
        pump_retired_drain_all_outside_locks(rel_fn);
    }
}

void dw8_android_release_native_window(dw8_window_lease_t *lease) {
    release_lease_common(lease, 0);
}

int dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease) {
    (void)pthread_once(&g_cv_once, init_surface_cv);
    if (!out_lease) return 0;
    out_lease->win = NULL;
    out_lease->generation = 0u;
    out_lease->valid = 0;

    void *win = NULL;
    uint32_t gen = 0u;
    void (*acq_fn)(void *) = NULL;
    struct timespec deadline = deadline_from_now(DW8_SURFACE_PRESENT_WAIT_NS);

    pthread_mutex_lock(&g_surface_mutex);
    for (;;) {
        pthread_mutex_lock(&g_state_mutex);
        if (g_state == DW8_SURFACE_STATE_DESTROYED || g_stop_requested) {
            pthread_mutex_unlock(&g_state_mutex);
            break;
        }
        if (g_state == DW8_SURFACE_STATE_BOUND_ACTIVE &&
            g_surface_ready && !g_app_paused &&
            g_active_win != NULL && g_active_bound_gen != 0u) {
            win = g_active_win;
            gen = g_active_bound_gen;
            g_active_presents++;
            g_total_active_presents++;
            acq_fn = g_ops.acquire ? g_ops.acquire : noop_acquire;
            pthread_mutex_unlock(&g_state_mutex);
            break;
        }
        pthread_mutex_unlock(&g_state_mutex);
        int rc = pthread_cond_timedwait(&g_surface_cv, &g_surface_mutex, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }

    if (win && acq_fn) {
        acq_fn(win);
        out_lease->win = win;
        out_lease->generation = gen;
        out_lease->valid = 1;
    }
    pthread_mutex_unlock(&g_surface_mutex);
    return (win != NULL) ? 1 : 0;
}

void dw8_android_release_window_after_present(dw8_window_lease_t *lease) {
    release_lease_common(lease, 1);
}

int dw8_android_is_surface_gen_stale(uint32_t gen) {
    pthread_mutex_lock(&g_state_mutex);
    uint32_t active = g_active_bound_gen;
    pthread_mutex_unlock(&g_state_mutex);
    return (gen != active || active == 0u) ? 1 : 0;
}

uint32_t dw8_android_get_active_bound_gen(void) {
    pthread_mutex_lock(&g_state_mutex);
    uint32_t active = g_active_bound_gen;
    pthread_mutex_unlock(&g_state_mutex);
    return active;
}

int dw8_android_get_leased_window_size(uint32_t *out_w, uint32_t *out_h) {
    pthread_mutex_lock(&g_state_mutex);
    int ok = (g_state == DW8_SURFACE_STATE_BOUND_ACTIVE && g_active_win != NULL && g_active_bound_gen != 0u);
    uint32_t w = ok ? g_active_width : 0u;
    uint32_t h = ok ? g_active_height : 0u;
    pthread_mutex_unlock(&g_state_mutex);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return ok;
}

dw8_surface_lease_state_t dw8_surface_lease_get_state(void) {
    pthread_mutex_lock(&g_state_mutex);
    dw8_surface_lease_state_t s = g_state;
    pthread_mutex_unlock(&g_state_mutex);
    return s;
}

uint32_t dw8_surface_lease_get_retired_count(void) {
    pthread_mutex_lock(&g_state_mutex);
    uint32_t n = g_retired_count;
    pthread_mutex_unlock(&g_state_mutex);
    return n;
}
