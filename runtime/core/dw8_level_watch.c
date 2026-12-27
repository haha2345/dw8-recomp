/*
 * runtime/core/dw8_level_watch.c
 *
 * Level-transition debounce state machine for deferred memory reclamation.
 */
#include "dw8_level_watch.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef DW8_WD_EXEMPT_MEM_RECLAIM
#define DW8_WD_EXEMPT_MEM_RECLAIM (1u << 7)
#endif

__attribute__((weak)) extern void dw8_mem_on_level_transition(void);
__attribute__((weak)) extern void dw8_watchdog_set_exempt(uint32_t mask, int enable);

int dw8_level_watch_env_enabled(void) {
    const char *env = getenv("DW8_LEVEL_RECLAIM");
    if (!env || env[0] == '\0') {
        return 1;
    }
    return (strcmp(env, "0") == 0) ? 0 : 1;
}

void dw8_level_watch_init(dw8_level_watch_t *w,
                          dw8_level_reclaim_cb_t on_reclaim,
                          void *user) {
    if (!w) return;
    memset(w, 0, sizeof(*w));
    w->state           = (uint32_t)DW8_LEVEL_STATE_IDLE;
    w->debounce_frames = DW8_LEVEL_WATCH_DEFAULT_DEBOUNCE;
    w->enabled         = (uint8_t)(dw8_level_watch_env_enabled() ? 1u : 0u);
    w->on_reclaim      = on_reclaim;
    w->user            = user;
}

void dw8_level_watch_reset(dw8_level_watch_t *w) {
    if (!w) return;
    w->state                   = (uint32_t)DW8_LEVEL_STATE_IDLE;
    w->loading_streak          = 0u;
    w->last_world_va           = 0u;
    w->pending_old_world_va    = 0u;
    w->reclaim_count           = 0u;
    w->has_seen_world          = 0u;
    w->reclaim_armed           = 0u;
    w->reclaim_fired_this_load = 0u;
}

void dw8_level_watch_set_enabled(dw8_level_watch_t *w, int enabled) {
    if (!w) return;
    w->enabled = enabled ? 1u : 0u;
}

void dw8_level_watch_set_debounce(dw8_level_watch_t *w, uint32_t frames) {
    if (!w) return;
    w->debounce_frames = (frames > 0u) ? frames : DW8_LEVEL_WATCH_DEFAULT_DEBOUNCE;
}

int dw8_level_watch_tick(dw8_level_watch_t *w,
                         int is_loading_or_prep,
                         uint32_t world_va) {
    if (!w) return 0;
    const uint32_t debounce = w->debounce_frames
                                ? w->debounce_frames
                                : DW8_LEVEL_WATCH_DEFAULT_DEBOUNCE;

    if (is_loading_or_prep) {
        if (w->state != (uint32_t)DW8_LEVEL_STATE_LOADING_OR_PREP) {
            w->state                   = (uint32_t)DW8_LEVEL_STATE_LOADING_OR_PREP;
            w->loading_streak          = 1u;
            w->reclaim_armed           = 0u;
            w->reclaim_fired_this_load = 0u;
            w->pending_old_world_va    = w->last_world_va;
        } else if (w->loading_streak < UINT32_MAX) {
            w->loading_streak++;
        }

        if (w->has_seen_world && !w->reclaim_fired_this_load &&
            w->loading_streak >= debounce) {
            w->reclaim_armed = 1u;
            if (world_va != 0u && world_va != w->pending_old_world_va) {
                const uint32_t old_va = w->pending_old_world_va;
                w->last_world_va           = world_va;
                w->reclaim_armed           = 0u;
                w->reclaim_fired_this_load = 1u;
                if (w->enabled) {
                    w->reclaim_count++;
                    if (w->on_reclaim) {
                        w->on_reclaim(old_va, world_va, w->user);
                    }
                    return 1;
                }
            }
        }
        return 0;
    }

    /* ACTIVE frame */
    int fired = 0;
    if (w->state == (uint32_t)DW8_LEVEL_STATE_LOADING_OR_PREP) {
        if (w->has_seen_world && w->reclaim_armed && !w->reclaim_fired_this_load &&
            world_va != 0u && world_va != w->pending_old_world_va) {
            const uint32_t old_va = w->pending_old_world_va;
            w->last_world_va = world_va;
            if (w->enabled) {
                w->reclaim_count++;
                if (w->on_reclaim) {
                    w->on_reclaim(old_va, world_va, w->user);
                }
                fired = 1;
            }
        } else if (world_va != 0u) {
            w->last_world_va  = world_va;
            w->has_seen_world = 1u;
        }
        w->loading_streak          = 0u;
        w->reclaim_armed           = 0u;
        w->reclaim_fired_this_load = 0u;
    } else if (world_va != 0u) {
        w->last_world_va  = world_va;
        w->has_seen_world = 1u;
    }

    w->state = (uint32_t)DW8_LEVEL_STATE_ACTIVE;
    return fired;
}

/* ---------- Async level-transition reclaim dispatcher ---------- */

static pthread_mutex_t   g_lw_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_lw_cv = PTHREAD_COND_INITIALIZER;
static int               g_lw_inited = 0;
static int               g_lw_busy = 0;
static int               g_lw_thread_started = 0;
static pthread_t         g_lw_thread;
static uint64_t          g_lw_async_reclaim_count = 0u;
static dw8_level_watch_t g_lw_global;

static void *lw_async_reclaim_worker(void *arg) {
    (void)arg;
    if (dw8_watchdog_set_exempt) {
        dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 1);
    }
    if (dw8_mem_on_level_transition) {
        dw8_mem_on_level_transition();
    }
    if (dw8_watchdog_set_exempt) {
        dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 0);
    }

    pthread_mutex_lock(&g_lw_mtx);
    g_lw_async_reclaim_count++;
    g_lw_busy = 0;
    pthread_cond_broadcast(&g_lw_cv);
    pthread_mutex_unlock(&g_lw_mtx);
    return NULL;
}

void dw8_level_watch_trigger_async_reclaim(uint32_t old_world_va,
                                           uint32_t new_world_va,
                                           void *user) {
    (void)old_world_va;
    (void)new_world_va;
    (void)user;
    if (!dw8_level_watch_env_enabled()) {
        return;
    }

    pthread_t join_th;
    int need_join = 0;
    pthread_mutex_lock(&g_lw_mtx);
    if (g_lw_busy) {
        pthread_mutex_unlock(&g_lw_mtx);
        return;
    }
    if (g_lw_thread_started) {
        join_th = g_lw_thread;
        g_lw_thread_started = 0;
        need_join = 1;
    }
    g_lw_busy = 1;
    pthread_mutex_unlock(&g_lw_mtx);

    if (need_join) {
        pthread_join(join_th, NULL);
    }

    pthread_t th;
    if (pthread_create(&th, NULL, lw_async_reclaim_worker, NULL) != 0) {
        /* Fallback synchronously under exemption if thread spawn fails. */
        lw_async_reclaim_worker(NULL);
        return;
    }
    pthread_mutex_lock(&g_lw_mtx);
    g_lw_thread = th;
    g_lw_thread_started = 1;
    pthread_mutex_unlock(&g_lw_mtx);
}

int dw8_level_watch_on_frame(int is_loading_or_prep, uint32_t world_va) {
    pthread_mutex_lock(&g_lw_mtx);
    if (!g_lw_inited) {
        dw8_level_watch_init(&g_lw_global, dw8_level_watch_trigger_async_reclaim, NULL);
        g_lw_inited = 1;
    }
    dw8_level_watch_set_enabled(&g_lw_global, dw8_level_watch_env_enabled());
    int old_enabled = g_lw_global.enabled;
    dw8_level_reclaim_cb_t saved_cb = g_lw_global.on_reclaim;
    g_lw_global.on_reclaim = NULL;
    int fired = dw8_level_watch_tick(&g_lw_global, is_loading_or_prep, world_va);
    g_lw_global.on_reclaim = saved_cb;
    uint32_t old_va = g_lw_global.pending_old_world_va;
    uint32_t new_va = g_lw_global.last_world_va;
    pthread_mutex_unlock(&g_lw_mtx);

    if (fired && old_enabled) {
        dw8_level_watch_trigger_async_reclaim(old_va, new_va, NULL);
    }
    return fired;
}

void dw8_level_watch_wait_reclaim_idle(void) {
    pthread_t join_th;
    int need_join = 0;
    pthread_mutex_lock(&g_lw_mtx);
    while (g_lw_busy) {
        pthread_cond_wait(&g_lw_cv, &g_lw_mtx);
    }
    if (g_lw_thread_started) {
        join_th = g_lw_thread;
        g_lw_thread_started = 0;
        need_join = 1;
    }
    pthread_mutex_unlock(&g_lw_mtx);
    if (need_join) {
        pthread_join(join_th, NULL);
    }
}

void dw8_level_watch_global_reset(void) {
    dw8_level_watch_wait_reclaim_idle();
    pthread_mutex_lock(&g_lw_mtx);
    if (g_lw_inited) {
        dw8_level_watch_reset(&g_lw_global);
        dw8_level_watch_set_enabled(&g_lw_global, dw8_level_watch_env_enabled());
    }
    g_lw_async_reclaim_count = 0u;
    pthread_mutex_unlock(&g_lw_mtx);
}

uint64_t dw8_level_watch_get_async_reclaim_count(void) {
    pthread_mutex_lock(&g_lw_mtx);
    uint64_t v = g_lw_async_reclaim_count;
    pthread_mutex_unlock(&g_lw_mtx);
    return v;
}
