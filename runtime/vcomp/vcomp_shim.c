/*
 * runtime/vcomp/vcomp_shim.c
 *
 * Stage-1 single-threaded synchronous OpenMP shim covering all 9 VCOMP100.DLL
 * imports of Launch.exe (all verified __cdecl from Launch.exe call sites).
 */
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <stdio.h>

/* Thread-local dynamic loop state for _vcomp_for_dynamic_init / _next */
typedef struct {
    int32_t cur;
    int32_t last;
    int32_t step;
    int32_t chunk;
    int     active;
} vcomp_dyn_loop_t;

static _Thread_local vcomp_dyn_loop_t g_dyn_loop;
static int32_t g_num_threads = 1;

/* Instrumentation counters for VCOMP100 OpenMP microtasks */
#define DW8_VCOMP_MAX_TRACKED_TASKS 16
static uint64_t g_stat_vcomp_fork_total = 0;
static uint64_t g_stat_vcomp_static_init = 0;
static uint64_t g_stat_vcomp_dyn_init = 0;
static uint64_t g_stat_vcomp_dyn_next = 0;
static uint64_t g_stat_vcomp_get_num_procs = 0;
static uint32_t g_vcomp_task_vas[DW8_VCOMP_MAX_TRACKED_TASKS];
static uint64_t g_vcomp_task_counts[DW8_VCOMP_MAX_TRACKED_TASKS];
static uint32_t g_vcomp_task_num = 0;

static void vcomp_record_task(uint32_t microtask) {
    __atomic_fetch_add(&g_stat_vcomp_fork_total, 1u, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < g_vcomp_task_num; ++i) {
        if (g_vcomp_task_vas[i] == microtask) {
            __atomic_fetch_add(&g_vcomp_task_counts[i], 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    if (g_vcomp_task_num < DW8_VCOMP_MAX_TRACKED_TASKS) {
        uint32_t idx = g_vcomp_task_num++;
        g_vcomp_task_vas[idx] = microtask;
        g_vcomp_task_counts[idx] = 1u;
        fprintf(stderr, "[vcomp] First _vcomp_fork invocation of microtask 0x%08X\n", microtask);
    }
}

void dw8_vcomp_print_stats(void) {
    fprintf(stderr, "[vcomp] Stats: _vcomp_fork=%llu omp_get_num_procs=%llu static_init=%llu dyn_init=%llu dyn_next=%llu unique_tasks=%u",
            (unsigned long long)g_stat_vcomp_fork_total,
            (unsigned long long)g_stat_vcomp_get_num_procs,
            (unsigned long long)g_stat_vcomp_static_init,
            (unsigned long long)g_stat_vcomp_dyn_init,
            (unsigned long long)g_stat_vcomp_dyn_next,
            g_vcomp_task_num);
    for (uint32_t i = 0; i < g_vcomp_task_num; ++i) {
        fprintf(stderr, " [0x%08X:%llu]", g_vcomp_task_vas[i], (unsigned long long)g_vcomp_task_counts[i]);
    }
    fprintf(stderr, "\n");
}

static void vc_omp_get_num_procs(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_get_num_procs, 1u, __ATOMIC_RELAXED);
    DW8_RET_CDECL(c, 1u);
}

static void vc_omp_set_num_threads(CPU *c) {
    int32_t n = (int32_t)DW8_ARG(c, 0);
    g_num_threads = (n > 0) ? 1 : 1; /* Single-threaded Stage-1 bring-up */
    DW8_RET_CDECL_VOID(c);
}

static void vc_set_num_threads(CPU *c) {
    (void)DW8_ARG(c, 0);
    g_num_threads = 1;
    DW8_RET_CDECL_VOID(c);
}

static void vc_barrier(CPU *c) {
    /* No-op in single-threaded bring-up mode */
    DW8_RET_CDECL_VOID(c);
}

/*
 * void __cdecl _vcomp_fork(BOOL ifval, int nargs, void (__cdecl *microtask)(...), ...)
 * Synchronously invokes `microtask` once with its `nargs` guest arguments.
 */
static void vc_fork(CPU *c) {
    /* uint32_t ifval   = DW8_ARG(c, 0); */
    uint32_t nargs      = DW8_ARG(c, 1);
    uint32_t microtask  = DW8_ARG(c, 2);

    uint32_t saved_esp = c->esp;
    uint32_t args[32];
    if (nargs > 32) nargs = 32;
    for (uint32_t i = 0; i < nargs; ++i) {
        args[i] = rd32(saved_esp + 16u + i * 4u);
    }

    if (microtask != 0) {
        vcomp_record_task(microtask);
        for (uint32_t i = nargs; i > 0; --i) {
            push32(c, args[i - 1]);
        }
        push32(c, 0x0EFFFFFCu); /* sentinel return address for microtask */
        dispatch(c, microtask);
    }

    /* Restore stack and pop _vcomp_fork's return address (__cdecl caller cleans args) */
    c->esp = saved_esp + 4u;
}

/*
 * void __cdecl _vcomp_for_static_init(
 *     int first, int last, int step, int chunk,
 *     unsigned *p_loops, int *p_begin,
 *     int *p_start, int *p_stride, int *p_last_chunk)
 */
static void vc_for_static_init(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_static_init, 1u, __ATOMIC_RELAXED);
    int32_t  first        = (int32_t)DW8_ARG(c, 0);
    int32_t  last         = (int32_t)DW8_ARG(c, 1);
    int32_t  step         = (int32_t)DW8_ARG(c, 2);
    /* int32_t chunk      = (int32_t)DW8_ARG(c, 3); */
    uint32_t p_loops      = DW8_ARG(c, 4);
    uint32_t p_begin      = DW8_ARG(c, 5);
    uint32_t p_start      = DW8_ARG(c, 6);
    uint32_t p_stride     = DW8_ARG(c, 7);
    uint32_t p_last_chunk = DW8_ARG(c, 8);

    int has_work = (step > 0 && first <= last) || (step < 0 && first >= last);
    if (!has_work || step == 0) {
        if (p_loops)      wr32(p_loops, 0u);
        if (p_begin)      wr32(p_begin, (uint32_t)first);
        if (p_start)      wr32(p_start, (uint32_t)first);
        if (p_stride)     wr32(p_stride, (uint32_t)step);
        if (p_last_chunk) wr32(p_last_chunk, (uint32_t)last);
    } else {
        uint32_t total = (uint32_t)(((int64_t)last - (int64_t)first) / (int64_t)step) + 1u;
        if (p_loops)      wr32(p_loops, total);
        if (p_begin)      wr32(p_begin, (uint32_t)first);
        if (p_start)      wr32(p_start, (uint32_t)first);
        if (p_stride)     wr32(p_stride, (uint32_t)step);
        if (p_last_chunk) wr32(p_last_chunk, (uint32_t)last);
    }
    DW8_RET_CDECL_VOID(c);
}

static void vc_for_static_end(CPU *c) {
    DW8_RET_CDECL_VOID(c);
}

/*
 * void __cdecl _vcomp_for_dynamic_init(unsigned flags, int first, int last, int step, int chunk)
 */
static void vc_for_dynamic_init(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_dyn_init, 1u, __ATOMIC_RELAXED);
    /* uint32_t flags = DW8_ARG(c, 0); */
    int32_t first = (int32_t)DW8_ARG(c, 1);
    int32_t last  = (int32_t)DW8_ARG(c, 2);
    int32_t step  = (int32_t)DW8_ARG(c, 3);
    int32_t chunk = (int32_t)DW8_ARG(c, 4);
    if (chunk <= 0) chunk = 1;

    g_dyn_loop.cur    = first;
    g_dyn_loop.last   = last;
    g_dyn_loop.step   = step;
    g_dyn_loop.chunk  = chunk;
    g_dyn_loop.active = (step > 0 && first <= last) || (step < 0 && first >= last);
    DW8_RET_CDECL_VOID(c);
}

/*
 * int __cdecl _vcomp_for_dynamic_next(int *out_start, int *out_end)
 */
static void vc_for_dynamic_next(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_dyn_next, 1u, __ATOMIC_RELAXED);
    uint32_t out_start = DW8_ARG(c, 0);
    uint32_t out_end   = DW8_ARG(c, 1);

    if (!g_dyn_loop.active || g_dyn_loop.step == 0) {
        DW8_RET_CDECL(c, 0u);
        return;
    }

    int32_t start = g_dyn_loop.cur;
    int32_t end;
    if (g_dyn_loop.step > 0) {
        int64_t next_end = (int64_t)start + (int64_t)(g_dyn_loop.chunk - 1) * (int64_t)g_dyn_loop.step;
        end = (next_end > g_dyn_loop.last) ? g_dyn_loop.last : (int32_t)next_end;
        int64_t next_cur = (int64_t)end + (int64_t)g_dyn_loop.step;
        if (next_cur > g_dyn_loop.last) {
            g_dyn_loop.active = 0;
        } else {
            g_dyn_loop.cur = (int32_t)next_cur;
        }
    } else {
        int64_t next_end = (int64_t)start + (int64_t)(g_dyn_loop.chunk - 1) * (int64_t)g_dyn_loop.step;
        end = (next_end < g_dyn_loop.last) ? g_dyn_loop.last : (int32_t)next_end;
        int64_t next_cur = (int64_t)end + (int64_t)g_dyn_loop.step;
        if (next_cur < g_dyn_loop.last) {
            g_dyn_loop.active = 0;
        } else {
            g_dyn_loop.cur = (int32_t)next_cur;
        }
    }

    if (out_start) wr32(out_start, (uint32_t)start);
    if (out_end)   wr32(out_end, (uint32_t)end);
    DW8_RET_CDECL(c, 1u);
}

void dw8_register_vcomp_shims(void) {
    dw8_register_import("VCOMP100.DLL", "omp_get_num_procs",       vc_omp_get_num_procs);
    dw8_register_import("VCOMP100.DLL", "omp_set_num_threads",     vc_omp_set_num_threads);
    dw8_register_import("VCOMP100.DLL", "_vcomp_set_num_threads",  vc_set_num_threads);
    dw8_register_import("VCOMP100.DLL", "_vcomp_fork",             vc_fork);
    dw8_register_import("VCOMP100.DLL", "_vcomp_barrier",          vc_barrier);
    dw8_register_import("VCOMP100.DLL", "_vcomp_for_static_init",  vc_for_static_init);
    dw8_register_import("VCOMP100.DLL", "_vcomp_for_static_end",   vc_for_static_end);
    dw8_register_import("VCOMP100.DLL", "_vcomp_for_dynamic_init", vc_for_dynamic_init);
    dw8_register_import("VCOMP100.DLL", "_vcomp_for_dynamic_next", vc_for_dynamic_next);
}
