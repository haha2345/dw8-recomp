/*
 * runtime/vcomp/vcomp_shim.c
 *
 * Mode B multi-threaded persistent pthread OpenMP worker pool covering all 9
 * VCOMP100.DLL imports of Launch.exe (all verified __cdecl from Launch.exe
 * call sites; see docs/vcomp_openmp_spec.md).
 *
 * - Default pool capacity P: DW8_VCOMP_THREADS (clamped [1, 8]), or
 *   min(4, max(1, online_cpus)) when unset.
 * - Workers (P - 1 pthreads) are created lazily on the first _vcomp_fork with
 *   effective team size T > 1; T == 1 runs synchronously with zero overhead.
 * - Each worker owns a dedicated 512 KiB guest stack and dedicated guest TIB/SEH
 *   block (FS:[0..0x100]) and receives its own stack copy of microtask args.
 * - Full acquire-release / seq_cst synchronization for ARM64 weak memory model.
 */
#define _GNU_SOURCE

#include "../core/dispatch.h"
#include "../core/dw8_abi.h"
#include "../core/mem.h"
#include "../sim/y700_sim.h"
#include "../win32/win32_common.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void dw8_crash_register_own_thread(const char *thread_name);
__attribute__((weak)) extern void dw8_crash_set_active_cpu(void *cpu_ptr);
#endif

#define DW8_VCOMP_MAX_THREADS       8
#define DW8_VCOMP_MAX_ARGS          32
#define DW8_VCOMP_WORKER_STACK_SIZE (512u * 1024u)
#define DW8_VCOMP_MAX_TRACKED_TASKS 16

/* Thread-local dynamic loop state for T == 1 synchronous / nested path */
typedef struct {
    int64_t cur;
    int32_t last;
    int32_t step;
    int32_t chunk;
    int     active;
} vcomp_dyn_loop_t;

/* Shared team state for an active multi-threaded _vcomp_fork (T > 1) */
typedef struct vcomp_team {
    /* Dispatch state written under g_pool_mtx before broadcast */
    uint32_t microtask_va;
    uint32_t nargs;
    uint32_t args[DW8_VCOMP_MAX_ARGS];
    int32_t  team_size;
    uint64_t fork_gen;
    int      shutdown;

    /* Join completion counter (atomic) */
    int32_t  workers_remaining;

    /* Sense-reversing team barrier (atomic) */
    int32_t  barrier_count;
    int32_t  barrier_sense;

    /* Shared dynamic loop state */
    int64_t  dyn_cursor;
    int32_t  dyn_last;
    int32_t  dyn_step;
    int32_t  dyn_chunk;
    int32_t  dyn_active;
} vcomp_team_t;

typedef struct {
    int32_t   tid;          /* 1 .. P - 1 */
    int32_t   ktid;         /* Linux kernel TID (SYS_gettid) */
    pthread_t thread;
    uint32_t  stack_top;
    uint32_t  stack_bottom;
    uint32_t  tib_va;
    int       started;
} vcomp_worker_t;

/* Configuration & worker pool globals */
static pthread_once_t  g_cfg_once        = PTHREAD_ONCE_INIT;
static int32_t         g_pool_max_procs  = 1;
static int32_t         g_default_threads = 1;

/* Oryon 2+6 (SM8850P, silver_count == 0) CPU topology:
 *   CPU 7 (0x80): DW8_Main (Prime)
 *   CPU 6 (0x40): DW8_Render (Prime)
 *   CPU 5 (0x20): DW8_VkEnc (Perf)
 *   CPU 1..4 (0x1E): VCOMP OpenMP workers + VFS/FFmpeg (Perf)
 *   CPU 0 (0x01): ART / background / rumble (Perf)
 */
#define DW8_TOPO_MAX_CPUS      64
#define DW8_ORYON_MAIN_CPU     7
#define DW8_ORYON_VCOMP_MASK   0x1Eu /* CPU 1..4 */
#define DW8_ORYON_BG_MASK      0x01u /* CPU 0 */

typedef struct {
    int      probed;
    int      heterogeneous;
    int      total_online;
    int      main_cpus[DW8_TOPO_MAX_CPUS];
    int      main_count;
    int      prime_cpus[DW8_TOPO_MAX_CPUS];
    int      prime_count;
    int      perf_cpus[DW8_TOPO_MAX_CPUS];
    int      perf_count;
    int      vcomp_cpus[DW8_TOPO_MAX_CPUS];
    int      vcomp_count;
    int      bg_cpus[DW8_TOPO_MAX_CPUS];
    int      bg_count;
    int      silver_count;
    uint32_t vcomp_mask;
    unsigned long prime_khz;
    unsigned long perf_khz;
} dw8_cpu_topo_t;

static pthread_once_t g_topo_once = PTHREAD_ONCE_INIT;
static dw8_cpu_topo_t g_topo;

static int read_sysfs_ulong(const char *path, unsigned long *out_val) {
    if (dw8_y700_sim_is_enabled()) {
        char buf[64];
        if (dw8_y700_sim_read_sysfs(path, buf, sizeof(buf)) == 0) {
            unsigned long v = strtoul(buf, NULL, 10);
            if (out_val) *out_val = v;
            return 1;
        }
    }
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    unsigned long val = 0;
    int ok = (fscanf(fp, "%lu", &val) == 1);
    fclose(fp);
    if (ok && out_val) *out_val = val;
    return ok;
}

static void vcomp_probe_topology_once(void) {
    memset(&g_topo, 0, sizeof(g_topo));
    g_topo.probed = 1;

    dw8_y700_sim_topo_t sim_topo;
    int use_sim = (dw8_y700_sim_is_enabled() && dw8_y700_sim_get_topology(&sim_topo) == 0);

    int online_ids[DW8_TOPO_MAX_CPUS];
    unsigned long freqs[DW8_TOPO_MAX_CPUS];
    int count = 0;
    unsigned long max_khz = 0;
    unsigned long min_khz = ULONG_MAX;

    if (use_sim) {
        for (int cpu = 0; cpu < 8; ++cpu) {
            if (!(sim_topo.online_cpus > (uint32_t)cpu)) continue;
            online_ids[count] = cpu;
            freqs[count] = ((sim_topo.prime_mask & (1u << cpu)) != 0u)
                               ? (unsigned long)sim_topo.prime_max_khz
                               : (unsigned long)sim_topo.perf_max_khz;
            if (freqs[count] > max_khz) max_khz = freqs[count];
            if (freqs[count] < min_khz) min_khz = freqs[count];
            count++;
        }
    } else {
        int limit = CPU_SETSIZE < DW8_TOPO_MAX_CPUS ? CPU_SETSIZE : DW8_TOPO_MAX_CPUS;
        for (int cpu = 0; cpu < limit; ++cpu) {
            char online_path[128];
            unsigned long on = 1;
            snprintf(online_path, sizeof(online_path), "/sys/devices/system/cpu/cpu%d/online", cpu);
            if (read_sysfs_ulong(online_path, &on) && on == 0ul) {
                continue;
            }
            char freq_path[128];
            unsigned long khz = 0;
            snprintf(freq_path, sizeof(freq_path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
            if (!read_sysfs_ulong(freq_path, &khz) || khz == 0ul) {
                continue;
            }
            online_ids[count] = cpu;
            freqs[count] = khz;
            if (khz > max_khz) max_khz = khz;
            if (khz < min_khz) min_khz = khz;
            count++;
        }
    }

    g_topo.total_online = count;
    if (count < 2 || max_khz == 0ul || min_khz >= max_khz) {
        g_topo.heterogeneous = 0;
        if (count >= 8) {
            /* Even if cpufreq sysfs is absent/homogeneous (e.g. QEMU/WSL2), honor CPU 1..4 mask if 8 online */
            for (int c = 1; c <= 4; ++c) {
                g_topo.vcomp_cpus[g_topo.vcomp_count++] = c;
                g_topo.vcomp_mask |= (1u << c);
            }
            g_topo.bg_cpus[g_topo.bg_count++] = 0;
            g_topo.main_cpus[g_topo.main_count++] = DW8_ORYON_MAIN_CPU;
        } else {
            for (int i = 0; i < count; ++i) {
                g_topo.vcomp_cpus[g_topo.vcomp_count++] = online_ids[i];
                if (online_ids[i] < 32) g_topo.vcomp_mask |= (1u << online_ids[i]);
            }
        }
        return;
    }

    g_topo.heterogeneous = 1;
    g_topo.prime_khz = max_khz;
    g_topo.perf_khz  = min_khz;
    g_topo.silver_count = 0; /* Oryon 2+6 has zero Silver cores */

    for (int i = 0; i < count; ++i) {
        if (freqs[i] == max_khz) {
            g_topo.prime_cpus[g_topo.prime_count++] = online_ids[i];
        } else {
            g_topo.perf_cpus[g_topo.perf_count++] = online_ids[i];
            if (freqs[i] > g_topo.perf_khz) g_topo.perf_khz = freqs[i];
        }
    }

    /* DW8_Main -> highest Prime core (CPU 7 on Oryon 2+6; never CPU 6 DW8_Render) */
    if (g_topo.prime_count > 0) {
        g_topo.main_cpus[g_topo.main_count++] = g_topo.prime_cpus[g_topo.prime_count - 1];
    }

    /* Oryon 2+6 Perf partition: CPU 0 = ART/BG, CPU 1..4 = VCOMP (0x1E), CPU 5 = VkEnc */
    if (g_topo.perf_count >= 6) {
        g_topo.bg_cpus[g_topo.bg_count++] = g_topo.perf_cpus[0]; /* CPU 0 */
        for (int i = 1; i <= 4; ++i) {
            int cpu_id = g_topo.perf_cpus[i];
            g_topo.vcomp_cpus[g_topo.vcomp_count++] = cpu_id;
            if (cpu_id >= 0 && cpu_id < 32) g_topo.vcomp_mask |= (1u << cpu_id);
        }
    } else if (g_topo.perf_count > 0) {
        g_topo.bg_cpus[g_topo.bg_count++] = g_topo.perf_cpus[0];
        int start = (g_topo.perf_count > 2) ? 1 : 0;
        int end   = (g_topo.perf_count > 2) ? (g_topo.perf_count - 1) : g_topo.perf_count;
        for (int i = start; i < end; ++i) {
            int cpu_id = g_topo.perf_cpus[i];
            g_topo.vcomp_cpus[g_topo.vcomp_count++] = cpu_id;
            if (cpu_id >= 0 && cpu_id < 32) g_topo.vcomp_mask |= (1u << cpu_id);
        }
    }

    fprintf(stderr,
            "[vcomp] Oryon 2+6 Topology: online=%d Prime=%d(%luMHz) Perf=%d(%luMHz) Silver=%d VCOMP_mask=0x%02X\n",
            g_topo.total_online,
            g_topo.prime_count, g_topo.prime_khz / 1000ul,
            g_topo.perf_count,  g_topo.perf_khz / 1000ul,
            g_topo.silver_count,
            g_topo.vcomp_mask);
}

static int try_set_cpu_affinity_list(const int *cpus, int count) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!cpus || count <= 0) return 0;
    if (dw8_y700_sim_is_enabled()) {
        /* In offline sim, virtual CPU ids may exceed host/QEMU online set; do best-effort */
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int i = 0; i < count; ++i) {
            if (cpus[i] >= 0 && cpus[i] < CPU_SETSIZE) CPU_SET(cpus[i], &set);
        }
        (void)sched_setaffinity(0, sizeof(set), &set);
        return 1;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    int added = 0;
    for (int i = 0; i < count; ++i) {
        if (cpus[i] >= 0 && cpus[i] < CPU_SETSIZE) {
            CPU_SET(cpus[i], &set);
            added = 1;
        }
    }
    if (!added) return 0;
    return sched_setaffinity(0, sizeof(set), &set) == 0 ? 1 : 0;
#else
    (void)cpus; (void)count;
    return 0;
#endif
}

static void apply_cpu_affinity_list(const int *cpus, int count, const char *label) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!cpus || count <= 0) return;
    if (!try_set_cpu_affinity_list(cpus, count)) {
        fprintf(stderr, "[vcomp] Warning: sched_setaffinity(%s) failed: %s\n",
                label ? label : "?", strerror(errno));
    }
#else
    (void)cpus; (void)count; (void)label;
#endif
}

static int build_perf_cluster_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    for (int i = 0; i < g_topo.main_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.main_cpus[i];
    }
    for (int i = 0; i < g_topo.vcomp_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.vcomp_cpus[i];
    }
    return cnt;
}

static int g_main_on_prime = 0;
static int g_main_logged_prime = 0;
static int g_main_logged_perf_fallback = 0;

void dw8_cpu_pin_main_perf_cluster(void) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (!g_topo.heterogeneous) return;
    int perf_cpus[DW8_TOPO_MAX_CPUS];
    int perf_cnt = build_perf_cluster_cpus(perf_cpus, DW8_TOPO_MAX_CPUS);
    if (perf_cnt > 0) {
        (void)try_set_cpu_affinity_list(perf_cpus, perf_cnt);
    }
}

void dw8_cpu_pin_main_thread(void) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (!g_topo.heterogeneous || g_topo.main_count <= 0) return;

    if (try_set_cpu_affinity_list(g_topo.main_cpus, g_topo.main_count)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&g_main_logged_prime, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[vcomp] Pinned DW8_Main exclusively to Prime CPU %d (%lu MHz)\n",
                    g_topo.main_cpus[0], g_topo.prime_khz / 1000ul);
        }
        return;
    }

    /* Qualcomm core_ctl may keep Prime CPU paused briefly at startup; fall back to Main+VCOMP Perf */
    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    int perf_cpus[DW8_TOPO_MAX_CPUS];
    int perf_cnt = build_perf_cluster_cpus(perf_cpus, DW8_TOPO_MAX_CPUS);
    if (perf_cnt > 0 && try_set_cpu_affinity_list(perf_cpus, perf_cnt)) {
        if (!__atomic_exchange_n(&g_main_logged_perf_fallback, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr,
                    "[vcomp] Prime CPU %d paused at startup; pinned DW8_Main to Perf fallback (will promote)\n",
                    g_topo.main_cpus[0]);
        }
    }
}

int dw8_cpu_is_main_on_prime(void) {
    return __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
}

void dw8_cpu_pin_background_thread(void) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (g_topo.bg_count > 0) {
        apply_cpu_affinity_list(g_topo.bg_cpus, g_topo.bg_count, "bg->CPU0");
    }
}

void dw8_cpu_pin_guest_worker_thread(void) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (g_topo.vcomp_count > 0) {
        (void)try_set_cpu_affinity_list(g_topo.vcomp_cpus, g_topo.vcomp_count);
    }
}

static void vcomp_pin_worker_thread(void) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (g_topo.vcomp_count > 0) {
        apply_cpu_affinity_list(g_topo.vcomp_cpus, g_topo.vcomp_count, "worker->OryonPerf(1..4)");
    }
}

int dw8_vcomp_get_worker_cpu_mask(uint32_t *out_mask) {
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (out_mask) *out_mask = g_topo.vcomp_mask;
    return (g_topo.silver_count == 0) ? 0 : -1;
}

static pthread_mutex_t g_fork_serial_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_pool_mtx        = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pool_wake_cv    = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_pool_done_cv    = PTHREAD_COND_INITIALIZER;

static vcomp_team_t    g_team;
static vcomp_worker_t  g_workers[DW8_VCOMP_MAX_THREADS];
static int             g_pool_initialized    = 0;
static int32_t         g_pool_active_workers = 0;

/* Per-thread OpenMP execution state */
static _Thread_local int32_t          g_tls_vcomp_tid         = 0;
static _Thread_local int32_t          g_tls_vcomp_team_size   = 1;
static _Thread_local int32_t          g_tls_next_fork_threads = 0;
static _Thread_local int              g_tls_in_parallel       = 0;
static _Thread_local int32_t          g_tls_barrier_sense     = 0;
static _Thread_local vcomp_team_t    *g_tls_team              = NULL;
static _Thread_local vcomp_dyn_loop_t g_tls_dyn_loop;

/* Instrumentation counters */
static pthread_mutex_t g_stats_mtx              = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_stat_vcomp_fork_total  = 0;
static uint64_t        g_stat_vcomp_mt_forks    = 0;
static uint64_t        g_stat_vcomp_static_init = 0;
static uint64_t        g_stat_vcomp_dyn_init    = 0;
static uint64_t        g_stat_vcomp_dyn_next    = 0;
static uint64_t        g_stat_vcomp_barriers    = 0;
static uint64_t        g_stat_vcomp_get_num_procs = 0;
static uint32_t        g_vcomp_task_vas[DW8_VCOMP_MAX_TRACKED_TASKS];
static uint64_t        g_vcomp_task_counts[DW8_VCOMP_MAX_TRACKED_TASKS];
static uint32_t        g_vcomp_task_num = 0;
static int             g_ktgl_force_omp = -1;
static uint32_t        g_last_logged_ktgl_ctx = 0u;
static int             g_last_logged_ktgl_use_omp = -1;

#define DW8_KTGL_CTX_PTR_VA  0x00AAF1D4u
#define DW8_KTGL_CTX_VTBL_VA 0x00A1D5F0u
#define DW8_KTGL_CTX_OMP_OFF 0x34u

static int vcomp_should_force_ktgl_omp(void) {
    int v = __atomic_load_n(&g_ktgl_force_omp, __ATOMIC_ACQUIRE);
    if (v >= 0) return v;
    const char *env = getenv("DW8_KTGL_FORCE_OMP");
    v = (env && strcmp(env, "1") == 0) ? 1 : 0;
    __atomic_store_n(&g_ktgl_force_omp, v, __ATOMIC_RELEASE);
    return v;
}

void dw8_vcomp_check_ktgl_ctx(void) {
    if (dw8_mem_check_guest_range((uint64_t)DW8_KTGL_CTX_PTR_VA, 4u) != 0 ||
        !dw8_mem_is_committed(DW8_KTGL_CTX_PTR_VA, 4u)) {
        return;
    }
    uint32_t ctx = rd32(DW8_KTGL_CTX_PTR_VA);
    if (ctx < DW8_IMAGE_BASE || ctx > (DW8_HEAP_END - 0x38u) || (ctx & 3u) != 0u) {
        return;
    }
    if (dw8_mem_check_guest_range((uint64_t)ctx, 0x38u) != 0 ||
        !dw8_mem_is_committed(ctx, 0x38u)) {
        return;
    }
    uint32_t vtbl = rd32(ctx);
    int use_omp = (int)rd8(ctx + DW8_KTGL_CTX_OMP_OFF);
    if (vcomp_should_force_ktgl_omp() && vtbl == DW8_KTGL_CTX_VTBL_VA && use_omp == 0) {
        wr8(ctx + DW8_KTGL_CTX_OMP_OFF, 1u);
        use_omp = 1;
        fprintf(stderr, "[vcomp] KTGL: forced ktgl_use_omp=1 on ctx=0x%08X (vtbl=0x%08X)\n",
                ctx, vtbl);
    }
    if (ctx != g_last_logged_ktgl_ctx || use_omp != g_last_logged_ktgl_use_omp) {
        g_last_logged_ktgl_ctx = ctx;
        g_last_logged_ktgl_use_omp = use_omp;
        fprintf(stderr, "[vcomp] KTGL: ktgl_ctx=0x%08X ktgl_use_omp=%d\n", ctx, use_omp);
    }
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void vcomp_init_config_once(void) {
    int32_t p = 1;
    const char *env = getenv("DW8_VCOMP_THREADS");
    if (env && env[0] != '\0') {
        p = clamp_i32(atoi(env), 1, DW8_VCOMP_MAX_THREADS);
    } else {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpu < 1) ncpu = 1;
        p = (ncpu > 4) ? 4 : (int32_t)ncpu;
    }
    g_pool_max_procs = p;
    __atomic_store_n(&g_default_threads, p, __ATOMIC_RELEASE);
}

static int32_t vcomp_get_max_procs(void) {
    pthread_once(&g_cfg_once, vcomp_init_config_once);
    return g_pool_max_procs;
}

static void vcomp_record_task(uint32_t microtask) {
    __atomic_fetch_add(&g_stat_vcomp_fork_total, 1u, __ATOMIC_RELAXED);
    uint32_t n = __atomic_load_n(&g_vcomp_task_num, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) {
        if (g_vcomp_task_vas[i] == microtask) {
            __atomic_fetch_add(&g_vcomp_task_counts[i], 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    pthread_mutex_lock(&g_stats_mtx);
    for (uint32_t i = 0; i < g_vcomp_task_num; ++i) {
        if (g_vcomp_task_vas[i] == microtask) {
            __atomic_fetch_add(&g_vcomp_task_counts[i], 1u, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_stats_mtx);
            return;
        }
    }
    if (g_vcomp_task_num < DW8_VCOMP_MAX_TRACKED_TASKS) {
        uint32_t idx = g_vcomp_task_num;
        g_vcomp_task_vas[idx] = microtask;
        g_vcomp_task_counts[idx] = 1u;
        __atomic_store_n(&g_vcomp_task_num, idx + 1u, __ATOMIC_RELEASE);
        fprintf(stderr, "[vcomp] First _vcomp_fork invocation of microtask 0x%08X (pool=%d)\n",
                microtask, vcomp_get_max_procs());
    }
    pthread_mutex_unlock(&g_stats_mtx);
}

void dw8_vcomp_print_stats(void) {
    dw8_vcomp_check_ktgl_ctx();
    uint32_t n = __atomic_load_n(&g_vcomp_task_num, __ATOMIC_ACQUIRE);
    fprintf(stderr,
            "[vcomp] Stats: pool=%d _vcomp_fork=%llu (mt=%llu) omp_get_num_procs=%llu "
            "static_init=%llu dyn_init=%llu dyn_next=%llu barriers=%llu unique_tasks=%u",
            vcomp_get_max_procs(),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_fork_total, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_mt_forks, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_get_num_procs, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_static_init, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_dyn_init, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_dyn_next, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_stat_vcomp_barriers, __ATOMIC_RELAXED),
            n);
    for (uint32_t i = 0; i < n; ++i) {
        fprintf(stderr, " [0x%08X:%llu]", g_vcomp_task_vas[i],
                (unsigned long long)__atomic_load_n(&g_vcomp_task_counts[i], __ATOMIC_RELAXED));
    }
    fprintf(stderr, "\n");
}

/* Sense-reversing team barrier with bounded spin + futex wait/wake */
static void vcomp_team_barrier(vcomp_team_t *team) {
    if (!team) return;
    int32_t T = team->team_size;
    if (T <= 1) return;

    int32_t my_sense = g_tls_barrier_sense ^ 1;
    g_tls_barrier_sense = my_sense;

    int32_t arrived = __atomic_add_fetch(&team->barrier_count, 1, __ATOMIC_SEQ_CST);
    if (arrived == T) {
        __atomic_store_n(&team->barrier_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&team->barrier_sense, my_sense, __ATOMIC_SEQ_CST);
#ifdef __linux__
        (void)syscall(SYS_futex, &team->barrier_sense, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#endif
    } else {
        for (uint32_t spins = 0; spins < 64u; ++spins) {
            if (__atomic_load_n(&team->barrier_sense, __ATOMIC_ACQUIRE) == my_sense) {
                return;
            }
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
            __asm__ __volatile__("pause" ::: "memory");
#endif
        }
        int32_t cur;
        while ((cur = __atomic_load_n(&team->barrier_sense, __ATOMIC_ACQUIRE)) != my_sense) {
#ifdef __linux__
            (void)syscall(SYS_futex, &team->barrier_sense, FUTEX_WAIT_PRIVATE, cur, NULL, NULL, 0);
#else
            sched_yield();
#endif
        }
    }
}

static void *vcomp_worker_main(void *arg) {
    DW8_X28_ENTER_HOST();
    dw8_x28_ensure_base();
    vcomp_worker_t *w = (vcomp_worker_t *)arg;
    int32_t tid = w->tid;

#if defined(__linux__) || defined(__ANDROID__)
    {
        char tname[16];
        snprintf(tname, sizeof(tname), "DW8_VCOMP_%d", tid);
        (void)pthread_setname_np(pthread_self(), tname);
#if defined(__GNUC__) || defined(__clang__)
        if ((uintptr_t)dw8_crash_register_own_thread != 0u) {
            dw8_crash_register_own_thread(tname);
            dw8_x28_ensure_base();
        }
#endif
    }
#ifdef SYS_gettid
    __atomic_store_n(&w->ktid, (int32_t)syscall(SYS_gettid), __ATOMIC_RELEASE);
#endif
#endif
    vcomp_pin_worker_thread();

    uint64_t last_gen = 0;
    for (;;) {
        pthread_mutex_lock(&g_pool_mtx);
        while (!g_team.shutdown && (g_team.fork_gen == last_gen || tid >= g_team.team_size)) {
            pthread_cond_wait(&g_pool_wake_cv, &g_pool_mtx);
        }
        if (g_team.shutdown) {
            pthread_mutex_unlock(&g_pool_mtx);
            break;
        }
        last_gen            = g_team.fork_gen;
        uint32_t microtask  = g_team.microtask_va;
        uint32_t nargs      = g_team.nargs;
        uint32_t args[DW8_VCOMP_MAX_ARGS];
        if (nargs > 0) {
            memcpy(args, g_team.args, (size_t)nargs * sizeof(uint32_t));
        }
        int32_t team_size   = g_team.team_size;
        pthread_mutex_unlock(&g_pool_mtx);

        /* Publish per-worker OpenMP TLS */
        g_tls_vcomp_tid         = tid;
        g_tls_vcomp_team_size   = team_size;
        g_tls_in_parallel       = 1;
        g_tls_team              = &g_team;
        g_tls_barrier_sense     = 0;
        g_tls_next_fork_threads = 0;

        /* Fresh CPU state with private guest stack & TIB/SEH */
        CPU wcpu;
        memset(&wcpu, 0, sizeof(wcpu));
        wcpu.esp     = w->stack_top;
        wcpu.ebp     = w->stack_top;
        wcpu.fs_base = w->tib_va;
        wcpu.fpu_top = 0;
        wcpu.df      = 0;

        /* Private stack copy of args[nargs-1..0] + sentinel return VA */
        for (uint32_t i = nargs; i > 0; --i) {
            push32(&wcpu, args[i - 1]);
        }
        push32(&wcpu, 0x0EFFFFFCu);

        dw8_y700_sim_apply_thread_fp_env();
        dw8_x28_ensure_base();
#if defined(__GNUC__) || defined(__clang__)
        if ((uintptr_t)dw8_crash_set_active_cpu != 0u) {
            dw8_crash_set_active_cpu(&wcpu);
        }
#endif
        dw8_x28_dispatch(&wcpu, microtask);
#if defined(__GNUC__) || defined(__clang__)
        if ((uintptr_t)dw8_crash_set_active_cpu != 0u) {
            dw8_crash_set_active_cpu(NULL);
        }
#endif

        /* Reset per-worker TLS outside parallel region */
        g_tls_team            = NULL;
        g_tls_in_parallel     = 0;
        g_tls_vcomp_tid       = 0;
        g_tls_vcomp_team_size = 1;

        /* Release-ordered completion signal for join barrier */
        int32_t rem = __atomic_sub_fetch(&g_team.workers_remaining, 1, __ATOMIC_SEQ_CST);
        if (rem == 0) {
            pthread_mutex_lock(&g_pool_mtx);
            pthread_cond_signal(&g_pool_done_cv);
            pthread_mutex_unlock(&g_pool_mtx);
        }
    }
    DW8_X28_EXIT_HOST();
    return NULL;
}

static void vcomp_ensure_pool_started(void) {
    pthread_mutex_lock(&g_pool_mtx);
    if (g_pool_initialized) {
        pthread_mutex_unlock(&g_pool_mtx);
        return;
    }

    int32_t max_p = vcomp_get_max_procs();
    int32_t created = 0;
    memset(&g_team, 0, sizeof(g_team));
    g_team.shutdown = 0;
    for (int32_t tid = 1; tid < max_p; ++tid) {
        vcomp_worker_t *w = &g_workers[tid];
        memset(w, 0, sizeof(*w));
        w->tid = tid;

        uint32_t sbot = 0;
        uint32_t stop = dw8_stack_alloc(DW8_VCOMP_WORKER_STACK_SIZE, &sbot);
        if (!stop) {
            fprintf(stderr, "[vcomp] Warning: failed to allocate guest stack for worker %d\n", tid);
            break;
        }
        uint32_t tib = dw8_tib_alloc(0x7C00u + (uint32_t)tid, stop, sbot);
        if (!tib) {
            fprintf(stderr, "[vcomp] Warning: failed to allocate guest TIB for worker %d\n", tid);
            dw8_stack_free(sbot, DW8_VCOMP_WORKER_STACK_SIZE);
            break;
        }
        w->stack_top    = stop;
        w->stack_bottom = sbot;
        w->tib_va       = tib;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        size_t wstack = dw8_y700_sim_get_worker_stack_size();
        if (wstack > 0u) {
            (void)pthread_attr_setstacksize(&attr, wstack);
        }
        int pc_rc = pthread_create(&w->thread, &attr, vcomp_worker_main, w);
        pthread_attr_destroy(&attr);
        if (pc_rc != 0) {
            fprintf(stderr, "[vcomp] Warning: pthread_create failed for worker %d\n", tid);
            dw8_tib_free(tib);
            dw8_stack_free(sbot, DW8_VCOMP_WORKER_STACK_SIZE);
            memset(w, 0, sizeof(*w));
            break;
        }
        w->started = 1;
        created++;
    }

    g_pool_active_workers = created;
    g_pool_initialized = 1;
    pthread_mutex_unlock(&g_pool_mtx);

    if (created > 0) {
        fprintf(stderr, "[vcomp] Started persistent OpenMP worker pool (%d workers + master = %d threads)\n",
                created, created + 1);
    }
}

void dw8_cpu_refresh_main_affinity(int force) {
#if defined(__linux__) || defined(__ANDROID__)
    pthread_once(&g_topo_once, vcomp_probe_topology_once);
    if (!g_topo.heterogeneous || g_topo.main_count <= 0) return;

    cpu_set_t prime_set;
    CPU_ZERO(&prime_set);
    for (int i = 0; i < g_topo.main_count; ++i) {
        if (g_topo.main_cpus[i] >= 0 && g_topo.main_cpus[i] < CPU_SETSIZE) {
            CPU_SET(g_topo.main_cpus[i], &prime_set);
        }
    }

    if (!force && __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE)) {
        cpu_set_t cur_set;
        CPU_ZERO(&cur_set);
        if (sched_getaffinity(0, sizeof(cur_set), &cur_set) == 0 && CPU_EQUAL(&cur_set, &prime_set)) {
            __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
            return;
        }
    }

    if (sched_setaffinity(0, sizeof(prime_set), &prime_set) == 0) {
        int was_on_prime = __atomic_exchange_n(&g_main_on_prime, 1, __ATOMIC_ACQ_REL);
        if (!__atomic_exchange_n(&g_main_logged_prime, 1, __ATOMIC_RELAXED) || !was_on_prime) {
            fprintf(stderr, "[vcomp] Promoted DW8_Main exclusively to Prime CPU %d (%lu MHz)\n",
                    g_topo.main_cpus[0], g_topo.prime_khz / 1000ul);
        }
    } else {
        __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        int perf_cpus[DW8_TOPO_MAX_CPUS];
        int perf_cnt = build_perf_cluster_cpus(perf_cpus, DW8_TOPO_MAX_CPUS);
        if (perf_cnt > 0) {
            (void)try_set_cpu_affinity_list(perf_cpus, perf_cnt);
        }
    }

    if (force && __atomic_load_n(&g_pool_initialized, __ATOMIC_ACQUIRE) && g_topo.vcomp_count > 0) {
        cpu_set_t vcomp_set;
        CPU_ZERO(&vcomp_set);
        for (int i = 0; i < g_topo.vcomp_count; ++i) {
            if (g_topo.vcomp_cpus[i] >= 0 && g_topo.vcomp_cpus[i] < CPU_SETSIZE) {
                CPU_SET(g_topo.vcomp_cpus[i], &vcomp_set);
            }
        }
        int32_t workers = __atomic_load_n(&g_pool_active_workers, __ATOMIC_ACQUIRE);
        for (int32_t i = 1; i <= workers && i < DW8_VCOMP_MAX_THREADS; ++i) {
            int32_t ktid = __atomic_load_n(&g_workers[i].ktid, __ATOMIC_ACQUIRE);
            if (ktid > 0) {
                (void)sched_setaffinity((pid_t)ktid, sizeof(vcomp_set), &vcomp_set);
            }
        }
    }
#else
    (void)force;
#endif
}

int dw8_vcomp_get_worker_tids(int32_t *out_tids, int max_tids) {
    if (!out_tids || max_tids <= 0) return 0;
    if (!__atomic_load_n(&g_pool_initialized, __ATOMIC_ACQUIRE)) return 0;
    int32_t workers = __atomic_load_n(&g_pool_active_workers, __ATOMIC_ACQUIRE);
    int out_cnt = 0;
    for (int32_t i = 1; i <= workers && i < DW8_VCOMP_MAX_THREADS && out_cnt < max_tids; ++i) {
        int32_t ktid = __atomic_load_n(&g_workers[i].ktid, __ATOMIC_ACQUIRE);
        if (ktid > 0) {
            out_tids[out_cnt++] = ktid;
        }
    }
    return out_cnt;
}

void dw8_vcomp_shutdown(void) {
    pthread_mutex_lock(&g_fork_serial_mtx);
    __atomic_store_n(&g_ktgl_force_omp, -1, __ATOMIC_RELEASE);
    g_last_logged_ktgl_ctx = 0u;
    g_last_logged_ktgl_use_omp = -1;
    pthread_mutex_lock(&g_pool_mtx);
    if (!g_pool_initialized) {
        memset(&g_team, 0, sizeof(g_team));
        memset(g_workers, 0, sizeof(g_workers));
        g_pool_active_workers = 0;
        pthread_mutex_unlock(&g_pool_mtx);
        pthread_mutex_unlock(&g_fork_serial_mtx);
        return;
    }
    g_team.shutdown = 1;
    pthread_cond_broadcast(&g_pool_wake_cv);
    pthread_mutex_unlock(&g_pool_mtx);

    for (int32_t tid = 1; tid < DW8_VCOMP_MAX_THREADS; ++tid) {
        if (g_workers[tid].started) {
            pthread_join(g_workers[tid].thread, NULL);
            g_workers[tid].started = 0;
        }
        if (g_workers[tid].tib_va) {
            dw8_tib_free(g_workers[tid].tib_va);
            g_workers[tid].tib_va = 0;
        }
        if (g_workers[tid].stack_bottom) {
            dw8_stack_free(g_workers[tid].stack_bottom, DW8_VCOMP_WORKER_STACK_SIZE);
            g_workers[tid].stack_bottom = 0;
            g_workers[tid].stack_top = 0;
        }
    }

    pthread_mutex_lock(&g_pool_mtx);
    memset(&g_team, 0, sizeof(g_team));
    memset(g_workers, 0, sizeof(g_workers));
    g_pool_active_workers = 0;
    g_pool_initialized = 0;
    pthread_mutex_unlock(&g_pool_mtx);

    pthread_mutex_lock(&g_stats_mtx);
    __atomic_store_n(&g_vcomp_task_num, 0u, __ATOMIC_RELEASE);
    memset(g_vcomp_task_vas, 0, sizeof(g_vcomp_task_vas));
    memset(g_vcomp_task_counts, 0, sizeof(g_vcomp_task_counts));
    pthread_mutex_unlock(&g_stats_mtx);

    __atomic_store_n(&g_default_threads, vcomp_get_max_procs(), __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_fork_serial_mtx);
}

static void vc_omp_get_num_procs(CPU *c) {
    dw8_vcomp_check_ktgl_ctx();
    __atomic_fetch_add(&g_stat_vcomp_get_num_procs, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_vcomp_serial_enabled && dw8_det_vcomp_serial_enabled()) {
        DW8_RET_CDECL(c, 1u);
        return;
    }
#endif
    DW8_RET_CDECL(c, (uint32_t)vcomp_get_max_procs());
}

static void vc_omp_set_num_threads(CPU *c) {
    int32_t n = (int32_t)DW8_ARG(c, 0);
    int32_t clamped = clamp_i32(n, 1, vcomp_get_max_procs());
    __atomic_store_n(&g_default_threads, clamped, __ATOMIC_RELEASE);
    DW8_RET_CDECL_VOID(c);
}

static void vc_set_num_threads(CPU *c) {
    int32_t n = (int32_t)DW8_ARG(c, 0);
    g_tls_next_fork_threads = clamp_i32(n, 1, vcomp_get_max_procs());
    DW8_RET_CDECL_VOID(c);
}

static void vc_barrier(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_barriers, 1u, __ATOMIC_RELAXED);
    if (g_tls_team != NULL && g_tls_vcomp_team_size > 1) {
        vcomp_team_barrier(g_tls_team);
    }
    DW8_RET_CDECL_VOID(c);
}

/*
 * void __cdecl _vcomp_fork(BOOL ifval, int nargs, void (__cdecl *microtask)(...), ...)
 */
static void vc_fork(CPU *c) {
    uint32_t ifval     = DW8_ARG(c, 0);
    uint32_t nargs     = DW8_ARG(c, 1);
    uint32_t microtask = DW8_ARG(c, 2);

    uint32_t saved_esp = c->esp;
    uint32_t args[DW8_VCOMP_MAX_ARGS];
    if (nargs > DW8_VCOMP_MAX_ARGS) nargs = DW8_VCOMP_MAX_ARGS;
    for (uint32_t i = 0; i < nargs; ++i) {
        args[i] = rd32(saved_esp + 16u + i * 4u);
    }

    int32_t max_p    = vcomp_get_max_procs();
    int32_t one_shot = g_tls_next_fork_threads;
    g_tls_next_fork_threads = 0;

    int32_t T;
    if (ifval == 0 || g_tls_in_parallel) {
        /* if(0) or nested parallel region runs synchronously with T = 1 */
        T = 1;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    } else if (dw8_det_vcomp_serial_enabled && dw8_det_vcomp_serial_enabled()) {
        /* RT-C05: DW8_DET_VCOMP_SERIAL=1 default under DW8_DETERMINISTIC=1 */
        T = 1;
#endif
    } else {
        int32_t req = (one_shot > 0)
            ? one_shot
            : __atomic_load_n(&g_default_threads, __ATOMIC_ACQUIRE);
        T = clamp_i32(req, 1, max_p);
    }

    if (microtask == 0) {
        c->esp = saved_esp + 4u;
        return;
    }

    vcomp_record_task(microtask);

    if (T > 1) {
        pthread_mutex_lock(&g_fork_serial_mtx);
        vcomp_ensure_pool_started();

        int32_t avail_T = 1 + g_pool_active_workers;
        if (T > avail_T) T = avail_T;

        if (T > 1) {
            __atomic_fetch_add(&g_stat_vcomp_mt_forks, 1u, __ATOMIC_RELAXED);

            pthread_mutex_lock(&g_pool_mtx);
            g_team.microtask_va = microtask;
            g_team.nargs        = nargs;
            if (nargs > 0) {
                memcpy(g_team.args, args, (size_t)nargs * sizeof(uint32_t));
            }
            g_team.team_size     = T;
            g_team.barrier_count = 0;
            g_team.barrier_sense = 0;
            g_team.dyn_cursor    = 0;
            g_team.dyn_last      = 0;
            g_team.dyn_step      = 1;
            g_team.dyn_chunk     = 1;
            g_team.dyn_active    = 0;
            __atomic_store_n(&g_team.workers_remaining, T - 1, __ATOMIC_RELEASE);
            g_team.fork_gen++;
            pthread_cond_broadcast(&g_pool_wake_cv);
            pthread_mutex_unlock(&g_pool_mtx);

            /* Execute master (tid = 0) on caller's CPU */
            g_tls_vcomp_tid       = 0;
            g_tls_vcomp_team_size = T;
            g_tls_in_parallel     = 1;
            g_tls_team            = &g_team;
            g_tls_barrier_sense   = 0;

            for (uint32_t i = nargs; i > 0; --i) {
                push32(c, args[i - 1]);
            }
            push32(c, 0x0EFFFFFCu);
            dispatch(c, microtask);
            c->esp = saved_esp + 4u;

            g_tls_team            = NULL;
            g_tls_in_parallel     = 0;
            g_tls_vcomp_tid       = 0;
            g_tls_vcomp_team_size = 1;

            /* Acquire-release join barrier: wait for all T - 1 workers */
            if (__atomic_load_n(&g_team.workers_remaining, __ATOMIC_ACQUIRE) > 0) {
                pthread_mutex_lock(&g_pool_mtx);
                while (__atomic_load_n(&g_team.workers_remaining, __ATOMIC_ACQUIRE) > 0) {
                    pthread_cond_wait(&g_pool_done_cv, &g_pool_mtx);
                }
                pthread_mutex_unlock(&g_pool_mtx);
            }

            pthread_mutex_unlock(&g_fork_serial_mtx);
            return;
        }
        pthread_mutex_unlock(&g_fork_serial_mtx);
    }

    /* Fast zero-overhead synchronous T == 1 path */
    int           prev_in_par   = g_tls_in_parallel;
    int32_t       prev_tid      = g_tls_vcomp_tid;
    int32_t       prev_tsize    = g_tls_vcomp_team_size;
    vcomp_team_t *prev_team     = g_tls_team;
    vcomp_dyn_loop_t prev_dyn   = g_tls_dyn_loop;

    g_tls_in_parallel     = 1;
    g_tls_vcomp_tid       = 0;
    g_tls_vcomp_team_size = 1;
    g_tls_team            = NULL;

    for (uint32_t i = nargs; i > 0; --i) {
        push32(c, args[i - 1]);
    }
    push32(c, 0x0EFFFFFCu);
    dispatch(c, microtask);

    g_tls_dyn_loop        = prev_dyn;
    g_tls_team            = prev_team;
    g_tls_vcomp_team_size = prev_tsize;
    g_tls_vcomp_tid       = prev_tid;
    g_tls_in_parallel     = prev_in_par;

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
    int32_t  chunk        = (int32_t)DW8_ARG(c, 3);
    uint32_t p_loops      = DW8_ARG(c, 4);
    uint32_t p_begin      = DW8_ARG(c, 5);
    uint32_t p_start      = DW8_ARG(c, 6);
    uint32_t p_stride     = DW8_ARG(c, 7);
    uint32_t p_last_chunk = DW8_ARG(c, 8);

    int32_t tid = g_tls_vcomp_tid;
    int32_t T   = g_tls_vcomp_team_size;
    if (T < 1) T = 1;
    if (tid < 0 || tid >= T) tid = 0;

    int has_work = (step > 0 && first <= last) || (step < 0 && first >= last);
    if (!has_work || step == 0) {
        if (p_loops)      wr32(p_loops, 0u);
        if (p_begin)      wr32(p_begin, (uint32_t)first);
        if (p_start)      wr32(p_start, (uint32_t)first);
        if (p_stride)     wr32(p_stride, (uint32_t)step);
        if (p_last_chunk) wr32(p_last_chunk, (uint32_t)last);
        DW8_RET_CDECL_VOID(c);
        return;
    }

    uint64_t total = (uint64_t)(((int64_t)last - (int64_t)first) / (int64_t)step) + 1u;
    if (chunk <= 0) chunk = 1;

    uint32_t loops = 0;
    int32_t  start = first;
    int32_t  stride = (int32_t)((int64_t)T * (int64_t)chunk * (int64_t)step);
    int32_t  last_chunk = last;

    if (chunk == 1) {
        /* Cyclic static(1) distribution (used by all 3 Launch.exe sites) */
        if ((uint64_t)(uint32_t)tid < total) {
            loops = (uint32_t)((total - 1u - (uint64_t)(uint32_t)tid) / (uint64_t)(uint32_t)T + 1u);
            start = (int32_t)((int64_t)first + (int64_t)tid * (int64_t)step);
        }
        stride = (int32_t)((int64_t)T * (int64_t)step);
    } else {
        /* General block-cyclic static(chunk) distribution */
        uint64_t num_chunks = (total + (uint64_t)(uint32_t)chunk - 1u) / (uint64_t)(uint32_t)chunk;
        if ((uint64_t)(uint32_t)tid < num_chunks) {
            loops = (uint32_t)((num_chunks - 1u - (uint64_t)(uint32_t)tid) / (uint64_t)(uint32_t)T + 1u);
            start = (int32_t)((int64_t)first + (int64_t)tid * (int64_t)chunk * (int64_t)step);
        }
        uint64_t last_chunk_idx = (num_chunks - 1u);
        last_chunk = (int32_t)((int64_t)first + (int64_t)last_chunk_idx * (int64_t)chunk * (int64_t)step);
    }

    if (p_loops)      wr32(p_loops, loops);
    if (p_begin)      wr32(p_begin, (uint32_t)start);
    if (p_start)      wr32(p_start, (uint32_t)start);
    if (p_stride)     wr32(p_stride, (uint32_t)stride);
    if (p_last_chunk) wr32(p_last_chunk, (uint32_t)last_chunk);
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

    int active = (step > 0 && first <= last) || (step < 0 && first >= last);

    vcomp_team_t *team = g_tls_team;
    if (team != NULL && g_tls_vcomp_team_size > 1) {
        /* Ensure any prior dynamic loop on this team has finished before mutating cursor */
        vcomp_team_barrier(team);
        if (g_tls_vcomp_tid == 0) {
            team->dyn_last   = last;
            team->dyn_step   = step;
            team->dyn_chunk  = chunk;
            team->dyn_active = active;
            __atomic_store_n(&team->dyn_cursor, (int64_t)first, __ATOMIC_RELEASE);
        }
        /* All T threads synchronize before anyone calls _vcomp_for_dynamic_next */
        vcomp_team_barrier(team);
    } else {
        g_tls_dyn_loop.cur    = (int64_t)first;
        g_tls_dyn_loop.last   = last;
        g_tls_dyn_loop.step   = step;
        g_tls_dyn_loop.chunk  = chunk;
        g_tls_dyn_loop.active = active;
    }

    DW8_RET_CDECL_VOID(c);
}

/*
 * int __cdecl _vcomp_for_dynamic_next(int *out_start, int *out_end)
 */
static void vc_for_dynamic_next(CPU *c) {
    __atomic_fetch_add(&g_stat_vcomp_dyn_next, 1u, __ATOMIC_RELAXED);
    uint32_t out_start = DW8_ARG(c, 0);
    uint32_t out_end   = DW8_ARG(c, 1);

    vcomp_team_t *team = g_tls_team;
    if (team != NULL && g_tls_vcomp_team_size > 1) {
        if (!team->dyn_active || team->dyn_step == 0) {
            DW8_RET_CDECL(c, 0u);
            return;
        }
        int64_t step   = (int64_t)team->dyn_step;
        int64_t chunk  = (int64_t)team->dyn_chunk;
        int64_t last   = (int64_t)team->dyn_last;
        int64_t stride = chunk * step;

        int64_t cur = __atomic_fetch_add(&team->dyn_cursor, stride, __ATOMIC_SEQ_CST);
        int64_t end;
        if (step > 0) {
            if (cur > last) {
                DW8_RET_CDECL(c, 0u);
                return;
            }
            end = cur + (chunk - 1) * step;
            if (end > last) end = last;
        } else {
            if (cur < last) {
                DW8_RET_CDECL(c, 0u);
                return;
            }
            end = cur + (chunk - 1) * step;
            if (end < last) end = last;
        }

        if (out_start) wr32(out_start, (uint32_t)(int32_t)cur);
        if (out_end)   wr32(out_end, (uint32_t)(int32_t)end);
        DW8_RET_CDECL(c, 1u);
        return;
    }

    /* Single-threaded / nested fast path */
    if (!g_tls_dyn_loop.active || g_tls_dyn_loop.step == 0) {
        DW8_RET_CDECL(c, 0u);
        return;
    }

    int64_t start = g_tls_dyn_loop.cur;
    int64_t step  = (int64_t)g_tls_dyn_loop.step;
    int64_t chunk = (int64_t)g_tls_dyn_loop.chunk;
    int64_t last  = (int64_t)g_tls_dyn_loop.last;
    int64_t end;

    if (step > 0) {
        int64_t next_end = start + (chunk - 1) * step;
        end = (next_end > last) ? last : next_end;
        int64_t next_cur = end + step;
        if (next_cur > last) {
            g_tls_dyn_loop.active = 0;
        } else {
            g_tls_dyn_loop.cur = next_cur;
        }
    } else {
        int64_t next_end = start + (chunk - 1) * step;
        end = (next_end < last) ? last : next_end;
        int64_t next_cur = end + step;
        if (next_cur < last) {
            g_tls_dyn_loop.active = 0;
        } else {
            g_tls_dyn_loop.cur = next_cur;
        }
    }

    if (out_start) wr32(out_start, (uint32_t)(int32_t)start);
    if (out_end)   wr32(out_end, (uint32_t)(int32_t)end);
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
