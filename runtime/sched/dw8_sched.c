/*
 * runtime/sched/dw8_sched.c
 *
 * Qualcomm SM8850P Oryon 2+6 dual-cluster scheduler for Lenovo Legion Y700 Gen 5:
 *   - Prime {6, 7} (4.61 GHz, 0xC0): DW8_Main (CPU 7, 0x80) & DW8_Render (CPU 6, 0x40), prio = -4
 *   - Perf  {0..5} (3.63 GHz, 0x3F):
 *       CPU 5 (0x20): DW8_VkEnc (16 MiB SPSC Vulkan command encoder)
 *       CPU 1..4 (0x1E): VCOMP OpenMP + VFS/FFmpeg + PSO compile + audio workers
 *       CPU 0 (0x01): ART / DW8_Rumble / DW8_Telemetry poller (200-500 ms)
 *   - Strict 3-thread ADPF APerformanceHintSession (DW8_Main, DW8_Render, DW8_VkEnc)
 *     with AWorkDuration v2 dlopen & 13,333,333 ns (120 Hz 2:1 -> 60 FPS) target
 *   - 10-frame Prime residency self-healing & DW8_Y700_SIM_TOPO=oryon_2p6 simulation hook
 */
#define _GNU_SOURCE
#include "dw8_sched.h"
#include "../sim/y700_sim.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#include <dlfcn.h>
#endif
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

/* ---- Topology state ---- */
static pthread_once_t g_topo_once = PTHREAD_ONCE_INIT;
static dw8_cpu_topo_t g_topo;

/* ---- Main/Render/VkEnc residency & self-healing state ---- */
static int      g_main_on_prime            = 0;
static int      g_main_logged_prime        = 0;
static int      g_main_logged_fallback     = 0;
static int32_t  g_main_tid                 = 0;
static int32_t  g_render_tid               = 0;
static int32_t  g_vk_enc_tid               = 0;
static int      g_split_active             = 0;

/* ---- Frame pacing & P99 telemetry sliding window (64 frames) ---- */
#define DW8_SCHED_METRIC_WIN 64u
static uint64_t g_frame_work_hist_ns[DW8_SCHED_METRIC_WIN];
static uint64_t g_frame_period_hist_ns[DW8_SCHED_METRIC_WIN];
static uint32_t g_frame_hist_idx           = 0;
static uint32_t g_frame_hist_count         = 0;
static uint64_t g_sched_prev_end_ns        = 0;
static uint64_t g_sched_last_log_ns        = 0;
static double   g_sched_latest_fps         = 60.0;
static double   g_sched_latest_p99_ms      = 0.0;
static int      g_oryon_route              = DW8_ORYON_ROUTE_PRIME;
static int      g_oryon_route_logged       = -1;

static uint32_t g_frame_counter            = 0u;
static uint64_t g_stat_prime_frames        = 0ull;
static uint64_t g_stat_fallback_frames     = 0ull;
static uint64_t g_stat_self_heal_checks    = 0ull;
static uint64_t g_stat_self_heal_promotes  = 0ull;
static uint64_t g_stat_misplaced_fixes     = 0ull;

/* ---- ADPF PerformanceHintSession bridge ---- */
#define DW8_ADPF_MAX_CRITICAL_THREADS 8
static pthread_mutex_t  g_adpf_lock               = PTHREAD_MUTEX_INITIALIZER;
static dw8_adpf_hooks_t g_adpf_hooks              = {0};
static void            *g_adpf_session            = NULL;
static int64_t          g_adpf_target_ns          = DW8_ADPF_TARGET_60HZ_NS;
static int64_t          g_adpf_target_override_ns = 0LL;
static uint64_t         g_stat_adpf_reps          = 0ull;
static int32_t          g_adpf_tids[DW8_ADPF_MAX_CRITICAL_THREADS];
static uint8_t          g_adpf_tid_prio[DW8_ADPF_MAX_CRITICAL_THREADS];
static int              g_adpf_tid_count          = 0;

#ifdef __ANDROID__
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
typedef struct AWorkDuration AWorkDuration;

typedef APerformanceHintManager *(*pfn_adpf_get_mgr_t)(void);
typedef APerformanceHintSession *(*pfn_adpf_create_t)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int            (*pfn_adpf_update_tgt_t)(APerformanceHintSession *, int64_t);
typedef int            (*pfn_adpf_report_actual_t)(APerformanceHintSession *, int64_t);
typedef int            (*pfn_adpf_set_threads_t)(APerformanceHintSession *, const int32_t *, size_t);
typedef void           (*pfn_adpf_close_t)(APerformanceHintSession *);

typedef int            (*pfn_adpf_report_actual2_t)(void *session, AWorkDuration *work_duration);
typedef int            (*pfn_adpf_set_power_eff_t)(void *session, bool prefer_power_efficiency);
typedef AWorkDuration *(*pfn_awork_create_t)(void);
typedef void           (*pfn_awork_release_t)(AWorkDuration *wd);
typedef void           (*pfn_awork_set_ns_t)(AWorkDuration *wd, int64_t ns);

static pthread_once_t           g_adpf_dl_once       = PTHREAD_ONCE_INIT;
static pfn_adpf_get_mgr_t       g_adpf_dl_get_mgr    = NULL;
static pfn_adpf_create_t        g_adpf_dl_create     = NULL;
static pfn_adpf_update_tgt_t    g_adpf_dl_update_tgt = NULL;
static pfn_adpf_report_actual_t g_adpf_dl_report1    = NULL;
static pfn_adpf_set_threads_t   g_adpf_dl_set_thds   = NULL;
static pfn_adpf_close_t         g_adpf_dl_close      = NULL;

static pfn_adpf_report_actual2_t g_adpf_report2      = NULL;
static pfn_adpf_set_power_eff_t g_adpf_set_power_eff = NULL;
static pfn_awork_create_t       g_awork_create       = NULL;
static pfn_awork_release_t      g_awork_release      = NULL;
static pfn_awork_set_ns_t       g_awork_set_start_ns = NULL;
static pfn_awork_set_ns_t       g_awork_set_total_ns = NULL;
static pfn_awork_set_ns_t       g_awork_set_cpu_ns   = NULL;
static pfn_awork_set_ns_t       g_awork_set_gpu_ns   = NULL;
static AWorkDuration           *g_adpf_work_dur      = NULL;

static void *builtin_adpf_create(const int32_t *tids, int count, int64_t target_ns) {
    if (!g_adpf_dl_get_mgr || !g_adpf_dl_create || !tids || count <= 0) return NULL;
    APerformanceHintManager *mgr = g_adpf_dl_get_mgr();
    if (!mgr) return NULL;
    return (void *)g_adpf_dl_create(mgr, tids, (size_t)count, target_ns);
}

static void builtin_adpf_report(void *session, int64_t actual_ns) {
    if (g_adpf_dl_report1 && session) {
        (void)g_adpf_dl_report1((APerformanceHintSession *)session, actual_ns);
    }
}

static void builtin_adpf_update_target(void *session, int64_t target_ns) {
    if (g_adpf_dl_update_tgt && session) {
        (void)g_adpf_dl_update_tgt((APerformanceHintSession *)session, target_ns);
    }
}

static void builtin_adpf_set_threads(void *session, const int32_t *tids, int count) {
    if (g_adpf_dl_set_thds && session && tids && count > 0) {
        (void)g_adpf_dl_set_thds((APerformanceHintSession *)session, tids, (size_t)count);
    }
}

static void builtin_adpf_close(void *session) {
    if (g_adpf_dl_close && session) {
        g_adpf_dl_close((APerformanceHintSession *)session);
    }
}

static void resolve_adpf_dl_once(void) {
    void *lib = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
    if (!lib) lib = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;

    g_adpf_dl_get_mgr    = (pfn_adpf_get_mgr_t)dlsym(lib, "APerformanceHint_getManager");
    g_adpf_dl_create     = (pfn_adpf_create_t)dlsym(lib, "APerformanceHint_createSession");
    g_adpf_dl_update_tgt = (pfn_adpf_update_tgt_t)dlsym(lib, "APerformanceHint_updateTargetWorkDuration");
    g_adpf_dl_report1    = (pfn_adpf_report_actual_t)dlsym(lib, "APerformanceHint_reportActualWorkDuration");
    g_adpf_dl_set_thds   = (pfn_adpf_set_threads_t)dlsym(lib, "APerformanceHint_setThreads");
    g_adpf_dl_close      = (pfn_adpf_close_t)dlsym(lib, "APerformanceHint_closeSession");

    pfn_adpf_report_actual2_t r2 =
        (pfn_adpf_report_actual2_t)dlsym(lib, "APerformanceHint_reportActualWorkDuration2");
    pfn_adpf_set_power_eff_t pe =
        (pfn_adpf_set_power_eff_t)dlsym(lib, "APerformanceHint_setPreferPowerEfficiency");
    pfn_awork_create_t cr =
        (pfn_awork_create_t)dlsym(lib, "AWorkDuration_create");
    pfn_awork_release_t rel =
        (pfn_awork_release_t)dlsym(lib, "AWorkDuration_release");
    pfn_awork_set_ns_t st =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos");
    pfn_awork_set_ns_t tot =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualTotalDurationNanos");
    pfn_awork_set_ns_t cpu =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualCpuDurationNanos");
    pfn_awork_set_ns_t gpu =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualGpuDurationNanos");

    if (pe) {
        g_adpf_set_power_eff = pe;
    }
    if (r2 && cr && rel && st && tot) {
        g_adpf_report2       = r2;
        g_awork_create       = cr;
        g_awork_release      = rel;
        g_awork_set_start_ns = st;
        g_awork_set_total_ns = tot;
        g_awork_set_cpu_ns   = cpu;
        g_awork_set_gpu_ns   = gpu;
    }

    if (g_adpf_dl_get_mgr && g_adpf_dl_create && !g_adpf_hooks.create_session) {
        g_adpf_hooks.create_session              = builtin_adpf_create;
        g_adpf_hooks.report_actual_work_duration = builtin_adpf_report;
        g_adpf_hooks.update_target_work_duration = builtin_adpf_update_target;
        g_adpf_hooks.set_threads                 = builtin_adpf_set_threads;
        g_adpf_hooks.close_session               = builtin_adpf_close;
    }
}
#endif

static int g_gpu_busy_pct            = 0;
static int g_prefer_power_eff_req    = 1; /* Default true on Y700 sweet-spot */
static int g_prefer_power_eff_active = -1;
static int g_last_adpf_rc            = 0;

#if defined(__linux__) || defined(__ANDROID__)
static clockid_t    g_main_cpu_clk       = (clockid_t)-1;
static clockid_t    g_render_cpu_clk     = (clockid_t)-1;
static clockid_t    g_vk_enc_cpu_clk     = (clockid_t)-1;
static volatile int g_has_main_clk       = 0;
static volatile int g_has_render_clk     = 0;
static volatile int g_has_vk_enc_clk     = 0;
static uint64_t     g_prev_main_cpu_ns   = 0ull;
static uint64_t     g_prev_render_cpu_ns = 0ull;
static uint64_t     g_prev_vk_enc_cpu_ns = 0ull;

static uint64_t sample_clk_delta_ns(int has_clk, clockid_t clk, uint64_t *prev_ns) {
    if (!has_clk || !prev_ns) return 0ull;
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) return 0ull;
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t prev = *prev_ns;
    *prev_ns = now;
    if (prev == 0ull || now < prev) return 0ull;
    uint64_t dt = now - prev;
    return (dt > 100000000ull) ? 100000000ull : dt;
}
#endif

/* ---- Lock-free MPMC DW8_Rumble ring queue (CPU 0) ---- */
typedef struct {
    uint32_t           seq;
    dw8_rumble_event_t ev;
} rumble_slot_t;

static rumble_slot_t         g_rumble_ring[DW8_RUMBLE_RING_CAP];
static uint32_t              g_rumble_head       = 0u;
static uint32_t              g_rumble_tail       = 0u;
static uint32_t              g_rumble_seq_gen    = 0u;
static int32_t               g_rumble_wake_futex = 0;
static uint64_t              g_stat_rumble_push  = 0ull;
static uint64_t              g_stat_rumble_pop   = 0ull;
static uint64_t              g_stat_rumble_drop  = 0ull;

static pthread_mutex_t       g_rumble_wlock      = PTHREAD_MUTEX_INITIALIZER;
static pthread_t             g_rumble_thread;
static int                   g_rumble_running    = 0;
static int                   g_rumble_stop       = 0;
static dw8_rumble_handler_fn g_rumble_handler    = NULL;
static void                 *g_rumble_user       = NULL;

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int use_sim_topology(void) {
    const char *env = getenv("DW8_Y700_SIM_TOPO");
    if (env && strcmp(env, "oryon_2p6") == 0) return 1;
    return dw8_y700_sim_is_enabled();
}

#if defined(__linux__) || defined(__ANDROID__)
static int read_sysfs_ulong(const char *path, unsigned long *out_val) {
    if (use_sim_topology()) {
        char buf[64];
        if (dw8_y700_sim_read_sysfs(path, buf, sizeof(buf)) == 0) {
            unsigned long val = 0ul;
            if (sscanf(buf, "%lu", &val) == 1) {
                if (out_val) *out_val = val;
                return 1;
            }
        }
    }
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    unsigned long val = 0ul;
    int ok = (fscanf(fp, "%lu", &val) == 1);
    fclose(fp);
    if (ok && out_val) *out_val = val;
    return ok;
}
#endif

static void probe_topology_once(void) {
    memset(&g_topo, 0, sizeof(g_topo));
    g_topo.probed = 1;

    if (use_sim_topology()) {
        dw8_y700_sim_topo_t st;
        if (dw8_y700_sim_get_topology(&st) == 0 && st.online_cpus >= 8u) {
            g_topo.simulated     = 1;
            g_topo.heterogeneous = 1;
            g_topo.total_online  = (int)st.online_cpus;
            g_topo.prime_khz     = st.prime_max_khz;
            g_topo.perf_khz      = st.perf_max_khz;
            for (int c = 0; c < 32 && c < g_topo.total_online; ++c) {
                uint32_t bit = 1u << (uint32_t)c;
                if (st.prime_mask & bit) {
                    g_topo.prime_cpus[g_topo.prime_count++] = c;
                    g_topo.prime_mask |= bit;
                } else if (st.perf_mask & bit) {
                    g_topo.perf_cpus[g_topo.perf_count++] = c;
                    g_topo.perf_mask |= bit;
                }
            }
            fprintf(stderr,
                    "[dw8_sched] Simulated Oryon 2+6 topology: online=%d Prime=%d(%luMHz,0x%02X) Perf=%d(%luMHz,0x%02X)\n",
                    g_topo.total_online,
                    g_topo.prime_count, g_topo.prime_khz / 1000ul, g_topo.prime_mask,
                    g_topo.perf_count, g_topo.perf_khz / 1000ul, g_topo.perf_mask);
            return;
        }
    }

#if defined(__linux__) || defined(__ANDROID__)
    int online_ids[DW8_SCHED_MAX_CPUS];
    unsigned long freqs[DW8_SCHED_MAX_CPUS];
    int count = 0;
    unsigned long max_khz = 0ul;
    unsigned long min_khz = ULONG_MAX;

    int limit = CPU_SETSIZE < DW8_SCHED_MAX_CPUS ? CPU_SETSIZE : DW8_SCHED_MAX_CPUS;
    for (int cpu = 0; cpu < limit; ++cpu) {
        char online_path[128];
        unsigned long on = 1ul;
        snprintf(online_path, sizeof(online_path), "/sys/devices/system/cpu/cpu%d/online", cpu);
        if (read_sysfs_ulong(online_path, &on) && on == 0ul) {
            continue;
        }
        char freq_path[128];
        unsigned long khz = 0ul;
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

    g_topo.total_online = count;
    if (count < 2 || max_khz == 0ul || min_khz >= max_khz) {
        g_topo.heterogeneous = 0;
        return;
    }

    g_topo.heterogeneous = 1;
    g_topo.prime_khz = max_khz;
    g_topo.perf_khz  = min_khz;

    for (int i = 0; i < count; ++i) {
        int cid = online_ids[i];
        uint32_t bit = (cid >= 0 && cid < 32) ? (1u << (uint32_t)cid) : 0u;
        if (freqs[i] == max_khz) {
            g_topo.prime_cpus[g_topo.prime_count++] = cid;
            g_topo.prime_mask |= bit;
        } else {
            /* Strictly Oryon 2+6: all non-Prime cores belong to the Perf cluster (0x3F) */
            g_topo.perf_cpus[g_topo.perf_count++] = cid;
            g_topo.perf_mask |= bit;
            if (freqs[i] > g_topo.perf_khz) g_topo.perf_khz = freqs[i];
        }
    }

    fprintf(stderr,
            "[dw8_sched] Oryon 2+6 topology: online=%d Prime=%d(%luMHz,0x%02X) Perf=%d(%luMHz,0x%02X)\n",
            g_topo.total_online,
            g_topo.prime_count, g_topo.prime_khz / 1000ul, g_topo.prime_mask,
            g_topo.perf_count, g_topo.perf_khz / 1000ul, g_topo.perf_mask);
#else
    g_topo.heterogeneous = 0;
#endif
}

static int is_oryon_2p6(void) {
    return (g_topo.heterogeneous && g_topo.prime_count == 2 && g_topo.perf_count >= 6);
}

static const char *oryon_route_name(int route) {
    switch (route) {
        case DW8_ORYON_ROUTE_PERF:   return "PERF";
        case DW8_ORYON_ROUTE_HYBRID: return "HYBRID";
        case DW8_ORYON_ROUTE_PRIME:
        default:                     return "PRIME";
    }
}

static unsigned long read_cpu_scaling_max_khz(int cpu, const char *fallback_policy_path,
                                              unsigned long default_khz) {
#if defined(__linux__) || defined(__ANDROID__)
    unsigned long khz = 0ul;
    if (cpu >= 0) {
        char path[128];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
        if (read_sysfs_ulong(path, &khz) && khz > 0ul) return khz;
    }
    if (fallback_policy_path && read_sysfs_ulong(fallback_policy_path, &khz) && khz > 0ul) {
        return khz;
    }
#else
    (void)cpu; (void)fallback_policy_path;
#endif
    return default_khz;
}

static int eval_oryon_route(unsigned long *out_p0_khz, unsigned long *out_p6_khz) {
    if (!is_oryon_2p6()) {
        if (out_p0_khz) *out_p0_khz = g_topo.perf_khz;
        if (out_p6_khz) *out_p6_khz = g_topo.prime_khz;
        return DW8_ORYON_ROUTE_PRIME;
    }
    unsigned long p0_khz = read_cpu_scaling_max_khz(
        g_topo.perf_cpus[g_topo.perf_count - 1],
        "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq",
        g_topo.perf_khz);
    unsigned long p6_khz = read_cpu_scaling_max_khz(
        g_topo.prime_cpus[g_topo.prime_count - 1],
        "/sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq",
        g_topo.prime_khz);
    if (out_p0_khz) *out_p0_khz = p0_khz;
    if (out_p6_khz) *out_p6_khz = p6_khz;

    const char *env = getenv("DW8_SCHED_ORYON_MODE");
    if (env && env[0]) {
        if (strcmp(env, "prime") == 0)  return DW8_ORYON_ROUTE_PRIME;
        if (strcmp(env, "perf") == 0)   return DW8_ORYON_ROUTE_PERF;
        if (strcmp(env, "hybrid") == 0) return DW8_ORYON_ROUTE_HYBRID;
    }

    if (p0_khz > p6_khz + 150000ul) {
        return DW8_ORYON_ROUTE_PERF;
    }
    if (p6_khz < 3000000ul && p0_khz > p6_khz) {
        return DW8_ORYON_ROUTE_HYBRID;
    }
    return DW8_ORYON_ROUTE_PRIME;
}

int dw8_sched_get_oryon_route(void) {
    return __atomic_load_n(&g_oryon_route, __ATOMIC_RELAXED);
}

#if defined(__linux__) || defined(__ANDROID__)
static int build_cpuset(const int *cpus, int count, cpu_set_t *out_set) {
    CPU_ZERO(out_set);
    int added = 0;
    for (int i = 0; i < count; ++i) {
        if (cpus[i] >= 0 && cpus[i] < CPU_SETSIZE) {
            CPU_SET(cpus[i], out_set);
            added = 1;
        }
    }
    return added;
}
#endif

static int try_set_affinity_pid_list(pid_t tid, const int *cpus, int count) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!cpus || count <= 0) return 0;
    cpu_set_t set;
    if (!build_cpuset(cpus, count, &set)) return 0;
    if (sched_setaffinity(tid, sizeof(set), &set) == 0) {
        return 1;
    }
    if (g_topo.simulated) {
        /* Host VM in offline simulation may have fewer than 8 physical vCPUs */
        return 1;
    }
    return 0;
#else
    (void)tid; (void)cpus; (void)count;
    return 0;
#endif
}

static int try_set_affinity_list(const int *cpus, int count) {
    return try_set_affinity_pid_list(0, cpus, count);
}

static int build_perf_fallback_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    for (int i = 0; i < g_topo.prime_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.prime_cpus[i];
    }
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    for (int i = 0; i < g_topo.perf_count && cnt < max_cpus; ++i) {
        if (enc_tid > 0 && is_oryon_2p6() && i == 5) continue;
        out_cpus[cnt++] = g_topo.perf_cpus[i];
    }
    return cnt;
}

/* CPU 1..4 (0x1E): VCOMP + VFS/FFmpeg + PSO compile workers (disjoint from CPU 0 BG & CPU 5 VkEnc) */
static int build_worker_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (is_oryon_2p6()) {
        int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
        if (route == DW8_ORYON_ROUTE_PERF) {
            int map[5] = {
                g_topo.perf_cpus[1], g_topo.perf_cpus[2],
                g_topo.perf_cpus[3], g_topo.prime_cpus[0],
                g_topo.prime_cpus[1]
            };
            for (int i = 0; i < 5 && cnt < max_cpus; ++i) out_cpus[cnt++] = map[i];
            return cnt;
        }
        if (route == DW8_ORYON_ROUTE_HYBRID) {
            int map[5] = {
                g_topo.perf_cpus[1], g_topo.perf_cpus[2],
                g_topo.perf_cpus[3], g_topo.perf_cpus[4],
                g_topo.prime_cpus[0]
            };
            for (int i = 0; i < 5 && cnt < max_cpus; ++i) out_cpus[cnt++] = map[i];
            return cnt;
        }
        /* Default PRIME route: CPU 1..4 (0x1E) */
        for (int i = 1; i <= 4 && i < g_topo.perf_count && cnt < max_cpus; ++i) {
            out_cpus[cnt++] = g_topo.perf_cpus[i];
        }
        return cnt;
    }
    for (int i = 0; i < g_topo.perf_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.perf_cpus[i];
    }
    return cnt;
}

/* CPU 0 (0x01): ART / DW8_Rumble / DW8_Telemetry / Background */
static int build_bg_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (is_oryon_2p6() && g_topo.perf_count >= 1) {
        if (cnt < max_cpus) out_cpus[cnt++] = g_topo.perf_cpus[0]; /* CPU 0 */
        return cnt;
    }
    for (int i = 0; i < g_topo.perf_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.perf_cpus[i];
    }
    return cnt;
}

static uint32_t cpu_list_mask(const int *cpus, int count) {
    uint32_t mask = 0u;
    for (int i = 0; i < count; ++i) {
        if (cpus[i] >= 0 && cpus[i] < 32) mask |= (1u << (uint32_t)cpus[i]);
    }
    return mask;
}

static int get_primary_main_cpu(void) {
    if (is_oryon_2p6()) {
        int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
        if (route == DW8_ORYON_ROUTE_PERF) {
            return g_topo.perf_cpus[5]; /* CPU 5 */
        }
        return g_topo.prime_cpus[g_topo.prime_count - 1]; /* CPU 7 */
    }
    if (g_topo.prime_count <= 0) return -1;
    return g_topo.prime_cpus[g_topo.prime_count - 1];
}

static int get_sibling_render_cpu(void) {
    if (is_oryon_2p6()) {
        int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
        if (route == DW8_ORYON_ROUTE_PERF)   return g_topo.perf_cpus[4]; /* CPU 4 */
        if (route == DW8_ORYON_ROUTE_HYBRID) return g_topo.perf_cpus[5]; /* CPU 5 */
        return g_topo.prime_cpus[0];                                     /* CPU 6 */
    }
    if (g_topo.prime_count < 2) return -1;
    return g_topo.prime_cpus[0];
}

static int get_vk_enc_cpu(void) {
    if (is_oryon_2p6() && g_topo.perf_count >= 6) {
        return g_topo.perf_cpus[5]; /* CPU 5 */
    }
    return -1;
}

uint32_t dw8_sched_get_role_cpu_mask(dw8_thread_role_t role) {
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous) return 0u;

    int cpus[DW8_SCHED_MAX_CPUS];
    int cnt = 0;
    switch (role) {
        case DW8_THREAD_MAIN: {
            int c = get_primary_main_cpu();
            if (c >= 0) cpus[cnt++] = c;
            break;
        }
        case DW8_THREAD_RENDER: {
            int c = get_sibling_render_cpu();
            if (c >= 0) cpus[cnt++] = c;
            break;
        }
        case DW8_THREAD_VK_ENC: {
            int c = get_vk_enc_cpu();
            if (c >= 0) {
                cpus[cnt++] = c;
            } else {
                cnt = build_worker_cpus(cpus, DW8_SCHED_MAX_CPUS);
            }
            break;
        }
        case DW8_THREAD_VCOMP:
        case DW8_THREAD_VFS:
        case DW8_THREAD_FFMPEG:
        case DW8_THREAD_PSO:
        case DW8_THREAD_AUDIO:
            cnt = build_worker_cpus(cpus, DW8_SCHED_MAX_CPUS);
            break;
        case DW8_THREAD_RUMBLE:
        case DW8_THREAD_TELEMETRY:
        case DW8_THREAD_BACKGROUND:
        default:
            cnt = build_bg_cpus(cpus, DW8_SCHED_MAX_CPUS);
            break;
    }
    return cpu_list_mask(cpus, cnt);
}

static void repin_oryon_runtime_threads(int32_t mtid, int32_t rtid) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!is_oryon_2p6()) return;
    int w_cpus[DW8_SCHED_MAX_CPUS];
    int b_cpus[DW8_SCHED_MAX_CPUS];
    int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
    int b_cnt = build_bg_cpus(b_cpus, DW8_SCHED_MAX_CPUS);

    DIR *td = opendir("/proc/self/task");
    if (!td) return;
    struct dirent *ent = NULL;
    while ((ent = readdir(td)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t tid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (tid <= 0 || tid == (pid_t)mtid || tid == (pid_t)rtid ||
            tid == (pid_t)__atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE)) continue;

        char cpath[96];
        snprintf(cpath, sizeof(cpath), "/proc/self/task/%s/comm", ent->d_name);
        FILE *cfp = fopen(cpath, "r");
        if (!cfp) continue;
        char cname[32] = "";
        int ok = (fgets(cname, sizeof(cname), cfp) != NULL);
        fclose(cfp);
        if (!ok) continue;

        if (strncmp(cname, "DW8_", 4) != 0) continue;
        if (strncmp(cname, "DW8_Main", 8) == 0 ||
            strncmp(cname, "DW8_Render", 10) == 0 ||
            strncmp(cname, "DW8_VkEnc", 9) == 0) continue;

        if (strncmp(cname, "DW8_Rumble", 10) == 0 ||
            strncmp(cname, "DW8_Telemetry", 13) == 0 ||
            strncmp(cname, "DW8_LogPipe", 11) == 0 ||
            strncmp(cname, "DW8_StopEsc", 11) == 0) {
            if (b_cnt > 0) (void)try_set_affinity_pid_list(tid, b_cpus, b_cnt);
        } else if (strncmp(cname, "DW8_Aud", 7) == 0) {
            if (w_cnt > 0) (void)try_set_affinity_pid_list(tid, w_cpus, w_cnt);
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -8);
        } else if (strncmp(cname, "DW8_VCOMP_", 10) == 0) {
            if (w_cnt > 0) (void)try_set_affinity_pid_list(tid, w_cpus, w_cnt);
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -4);
        } else {
            /* DW8_VFS*, DW8_FFmpeg*, DW8_VkPso* -> CPU 1..4 workers */
            if (w_cnt > 0) (void)try_set_affinity_pid_list(tid, w_cpus, w_cnt);
            (void)setpriority(PRIO_PROCESS, (id_t)tid, 0);
        }
    }
    closedir(td);
#else
    (void)mtid; (void)rtid;
#endif
}

static void update_oryon_route_if_needed(int32_t mtid, int32_t rtid, int *io_force) {
    if (!is_oryon_2p6()) return;
    unsigned long p0_khz = 0ul, p6_khz = 0ul;
    int new_route = eval_oryon_route(&p0_khz, &p6_khz);
    int prev_route = __atomic_exchange_n(&g_oryon_route, new_route, __ATOMIC_ACQ_REL);
    int prev_logged = __atomic_load_n(&g_oryon_route_logged, __ATOMIC_RELAXED);
    if (new_route != prev_route || prev_logged != new_route) {
        __atomic_store_n(&g_oryon_route_logged, new_route, __ATOMIC_RELEASE);
        if (io_force) *io_force = 1;
        int w_cpus[DW8_SCHED_MAX_CPUS];
        int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
        uint32_t w_mask = cpu_list_mask(w_cpus, w_cnt);
        fprintf(stderr,
                "[dw8_sched] Oryon route -> %s (p0_max=%luMHz p6_max=%luMHz Main=CPU%d Render=CPU%d VkEnc=CPU%d workers=0x%02X bg=CPU0)\n",
                oryon_route_name(new_route),
                p0_khz / 1000ul, p6_khz / 1000ul,
                get_primary_main_cpu(), get_sibling_render_cpu(), get_vk_enc_cpu(),
                w_mask);
        repin_oryon_runtime_threads(mtid, rtid);
    }
}

static void rumble_ring_reset(void) {
    for (uint32_t i = 0u; i < DW8_RUMBLE_RING_CAP; ++i) {
        g_rumble_ring[i].seq = i;
        memset(&g_rumble_ring[i].ev, 0, sizeof(g_rumble_ring[i].ev));
    }
    __atomic_store_n(&g_rumble_head, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rumble_tail, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rumble_seq_gen, 0u, __ATOMIC_RELEASE);
}

int dw8_sched_init(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif
    update_oryon_route_if_needed(0, 0, NULL);
    rumble_ring_reset();
    return 0;
}

static int is_prime_cpu_unpaused(int cpu) {
#if defined(__linux__) || defined(__ANDROID__)
    if (cpu < 0) return 0;
    if (g_topo.simulated) return 1;
    char path[128];
    unsigned long active = 1ul;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/core_ctl/active_cpus", cpu);
    if (read_sysfs_ulong(path, &active)) {
        return (active > 0ul) ? 1 : 0;
    }
    return 1;
#else
    (void)cpu;
    return 1;
#endif
}

static void adpf_close_session_locked(void) {
    if (g_adpf_session && g_adpf_hooks.close_session) {
        g_adpf_hooks.close_session(g_adpf_session);
    }
    g_adpf_session = NULL;
    g_prefer_power_eff_active = -1;
#ifdef __ANDROID__
    if (g_adpf_work_dur && g_awork_release) {
        g_awork_release(g_adpf_work_dur);
    }
    g_adpf_work_dur = NULL;
#endif
}

void dw8_sched_shutdown_adpf(void) {
    pthread_mutex_lock(&g_adpf_lock);
    adpf_close_session_locked();
    g_adpf_tid_count = 0;
    memset(g_adpf_tids, 0, sizeof(g_adpf_tids));
    memset(g_adpf_tid_prio, 0, sizeof(g_adpf_tid_prio));
    pthread_mutex_unlock(&g_adpf_lock);
}

void dw8_sched_shutdown(void) {
    dw8_rumble_stop_worker();
    dw8_sched_shutdown_adpf();
}

void dw8_sched_get_topology(dw8_cpu_topo_t *out) {
    if (!out) return;
    pthread_once(&g_topo_once, probe_topology_once);
    *out = g_topo;
}

void dw8_sched_get_stats(dw8_sched_stats_t *out) {
    if (!out) return;
    out->prime_residency_frames = __atomic_load_n(&g_stat_prime_frames, __ATOMIC_RELAXED);
    out->fallback_frames        = __atomic_load_n(&g_stat_fallback_frames, __ATOMIC_RELAXED);
    out->self_heal_checks       = __atomic_load_n(&g_stat_self_heal_checks, __ATOMIC_RELAXED);
    out->self_heal_promotions   = __atomic_load_n(&g_stat_self_heal_promotes, __ATOMIC_RELAXED);
    out->misplaced_fixes        = __atomic_load_n(&g_stat_misplaced_fixes, __ATOMIC_RELAXED);
    out->adpf_reports           = __atomic_load_n(&g_stat_adpf_reps, __ATOMIC_RELAXED);
    out->rumble_pushed          = __atomic_load_n(&g_stat_rumble_push, __ATOMIC_RELAXED);
    out->rumble_popped          = __atomic_load_n(&g_stat_rumble_pop, __ATOMIC_RELAXED);
    out->rumble_dropped         = __atomic_load_n(&g_stat_rumble_drop, __ATOMIC_RELAXED);
    out->main_on_prime          = __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
    out->prefer_power_efficiency = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&g_adpf_lock);
    out->adpf_active            = (g_adpf_session != NULL);
    out->adpf_thread_count      = g_adpf_tid_count;
    out->adpf_target_ns         = g_adpf_target_ns;
    pthread_mutex_unlock(&g_adpf_lock);
}

int dw8_sched_pin_main_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif
#if defined(SYS_gettid)
    int32_t cur_tid = (int32_t)syscall(SYS_gettid);
    if (__atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE) == 0 && cur_tid > 0) {
        __atomic_store_n(&g_main_tid, cur_tid, __ATOMIC_RELEASE);
    }
    if (cur_tid > 0 && cur_tid == __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_has_main_clk, __ATOMIC_ACQUIRE)) {
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_main_cpu_clk = clk;
            __atomic_store_n(&g_has_main_clk, 1, __ATOMIC_RELEASE);
        }
    }
#endif

    (void)setpriority(PRIO_PROCESS, 0, -4);

    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) {
        return 0;
    }

    int main_cpu = get_primary_main_cpu();
    if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu) &&
        try_set_affinity_list(&main_cpu, 1)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&g_main_logged_prime, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[dw8_sched] Pinned DW8_Main to Prime CPU %d (%lu MHz, prio=-4)\n",
                    main_cpu, g_topo.prime_khz / 1000ul);
        }
        return 1;
    }
    if (g_topo.prime_count > 1 && try_set_affinity_list(g_topo.prime_cpus, g_topo.prime_count)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        return 1;
    }

    /* Prime temporarily offline via core_ctl: fallback to Perf (CPU 1..4), self-heals within 10 frames */
    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    int w_cpus[DW8_SCHED_MAX_CPUS];
    int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
    if (w_cnt > 0 && try_set_affinity_list(w_cpus, w_cnt)) {
        if (!__atomic_exchange_n(&g_main_logged_fallback, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[dw8_sched] Prime CPU %d paused; fallback to Perf (0x%02X, will self-heal)\n",
                    main_cpu, cpu_list_mask(w_cpus, w_cnt));
        }
        return 0;
    }
    int perf_cpus[DW8_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_fallback_cpus(perf_cpus, DW8_SCHED_MAX_CPUS);
    if (perf_cnt > 0) (void)try_set_affinity_list(perf_cpus, perf_cnt);
    return 0;
}

int dw8_sched_register_render_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif
    (void)setpriority(PRIO_PROCESS, 0, -4);

#if defined(SYS_gettid)
    int32_t cur_tid = (int32_t)syscall(SYS_gettid);
    int32_t main_tid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    if (cur_tid <= 0) return 0;
    if (enc_tid > 0 && cur_tid == enc_tid) return 0;
    if (main_tid > 0 && cur_tid == main_tid) {
        return dw8_sched_pin_main_thread();
    }
    (void)pthread_setname_np(pthread_self(), "DW8_Render");

    __atomic_store_n(&g_render_tid, cur_tid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_split_active, 1, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_has_render_clk, __ATOMIC_ACQUIRE)) {
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_render_cpu_clk = clk;
            __atomic_store_n(&g_has_render_clk, 1, __ATOMIC_RELEASE);
        }
    }

    int ok_prime = 0;
    int ok_render = 0;
    if (g_topo.heterogeneous) {
        update_oryon_route_if_needed(main_tid, cur_tid, NULL);
        const int main_cpu = get_primary_main_cpu();
        const int sib_cpu  = get_sibling_render_cpu();
        if (g_topo.prime_count > 0 && main_tid > 0) {
            (void)setpriority(PRIO_PROCESS, (id_t)main_tid, -4);
            if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu)) {
                ok_prime = try_set_affinity_pid_list((pid_t)main_tid, &main_cpu, 1);
            }
            if (!ok_prime && g_topo.prime_count > 1) {
                ok_prime = try_set_affinity_pid_list((pid_t)main_tid, g_topo.prime_cpus, g_topo.prime_count);
            }
            if (!ok_prime) {
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                if (w_cnt > 0) (void)try_set_affinity_pid_list((pid_t)main_tid, w_cpus, w_cnt);
            }
            __atomic_store_n(&g_main_on_prime, ok_prime ? 1 : 0, __ATOMIC_RELEASE);
        }

        if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu)) {
            ok_render = try_set_affinity_pid_list(0, &sib_cpu, 1);
            int w_cpus[DW8_SCHED_MAX_CPUS];
            int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
            fprintf(stderr,
                    "[dw8_sched] Oryon 2+6 %s split: DW8_Main tid=%d -> CPU %d, DW8_Render tid=%d -> CPU %d (workers=0x%02X)\n",
                    oryon_route_name(__atomic_load_n(&g_oryon_route, __ATOMIC_RELAXED)),
                    main_tid, main_cpu, cur_tid, sib_cpu, cpu_list_mask(w_cpus, w_cnt));
        } else {
            int w_cpus[DW8_SCHED_MAX_CPUS];
            int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
            if (w_cnt > 0) ok_render = try_set_affinity_pid_list(0, w_cpus, w_cnt);
        }
    }

    int32_t tids[3];
    int n = 0;
    if (main_tid > 0) tids[n++] = main_tid;
    if (cur_tid > 0 && cur_tid != main_tid) tids[n++] = cur_tid;
    if (enc_tid > 0 && enc_tid != main_tid && enc_tid != cur_tid) tids[n++] = enc_tid;
    dw8_sched_attach_adpf_threads(tids, n, DW8_ADPF_TARGET_60HZ_NS);
    return (ok_prime || ok_render) ? 1 : 0;
#else
    return dw8_sched_pin_main_thread();
#endif
}

int dw8_sched_pin_render_thread(void) {
    return dw8_sched_register_render_thread();
}

int dw8_sched_pin_role_tid(int32_t tid, dw8_thread_role_t role) {
    pthread_once(&g_topo_once, probe_topology_once);
    pid_t target_pid = (tid > 0) ? (pid_t)tid : 0;

    switch (role) {
        case DW8_THREAD_MAIN:
            if (target_pid == 0) return dw8_sched_pin_main_thread();
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            {
                const int main_cpu = get_primary_main_cpu();
                if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu) &&
                    try_set_affinity_pid_list(target_pid, &main_cpu, 1)) {
                    return 1;
                }
                if (g_topo.prime_count > 0 &&
                    try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                    return 1;
                }
            }
            {
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
            }

        case DW8_THREAD_RENDER: {
            int32_t effective_tid = tid;
#if defined(SYS_gettid)
            if (effective_tid <= 0) effective_tid = (int32_t)syscall(SYS_gettid);
#endif
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            if (__atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE) &&
                effective_tid != __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE)) {
                const int sib_cpu = get_sibling_render_cpu();
                if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu) &&
                    try_set_affinity_pid_list(target_pid, &sib_cpu, 1)) {
                    return 1;
                }
                if (g_topo.prime_count >= 2 &&
                    try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                    return 1;
                }
            }
            {
                const int main_cpu = get_primary_main_cpu();
                if (main_cpu >= 0 && try_set_affinity_pid_list(target_pid, &main_cpu, 1)) {
                    return 1;
                }
            }
            return 0;
        }

        case DW8_THREAD_VK_ENC:
            if (target_pid == 0) return dw8_sched_pin_vk_enc_thread();
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -10);
            if (!g_topo.heterogeneous) return 0;
            {
                int cpu5 = get_vk_enc_cpu();
                if (cpu5 >= 0) return try_set_affinity_pid_list(target_pid, &cpu5, 1);
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
            }

        case DW8_THREAD_AUDIO:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -8);
            if (!g_topo.heterogeneous) return 0;
            {
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
            }

        case DW8_THREAD_VCOMP:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            {
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
            }

        case DW8_THREAD_VFS:
        case DW8_THREAD_FFMPEG:
        case DW8_THREAD_PSO:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, 0);
            if (!g_topo.heterogeneous) return 0;
            {
                int w_cpus[DW8_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
                return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
            }

        case DW8_THREAD_RUMBLE:
        case DW8_THREAD_TELEMETRY:
        case DW8_THREAD_BACKGROUND:
        default:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, 5);
            if (!g_topo.heterogeneous) return 0;
            {
                int b_cpus[DW8_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, DW8_SCHED_MAX_CPUS);
                return (b_cnt > 0) ? try_set_affinity_pid_list(target_pid, b_cpus, b_cnt) : 0;
            }
    }
}

int dw8_sched_pin_role(dw8_thread_role_t role) {
    return dw8_sched_pin_role_tid(0, role);
}

int dw8_sched_pin_guest_affinity_tid(int32_t tid, uint32_t win32_mask) {
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous) return 0;

    int32_t effective_tid = tid;
#if defined(SYS_gettid)
    if (effective_tid <= 0) effective_tid = (int32_t)syscall(SYS_gettid);
#endif
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    pid_t target_pid = (tid > 0) ? (pid_t)tid : 0;

    /* Never allow guest SetThreadAffinityMask to demote Main/Render/VkEnc */
    if (effective_tid > 0 && rtid > 0 && effective_tid == rtid) {
        return dw8_sched_pin_role_tid(tid, DW8_THREAD_RENDER);
    }
    if (effective_tid > 0 && mtid > 0 && effective_tid == mtid) {
        return dw8_sched_pin_role_tid(tid, DW8_THREAD_MAIN);
    }
    if (effective_tid > 0 && etid > 0 && effective_tid == etid) {
        return dw8_sched_pin_role_tid(tid, DW8_THREAD_VK_ENC);
    }

    (void)win32_mask;
    int w_cpus[DW8_SCHED_MAX_CPUS];
    int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
    return (w_cnt > 0) ? try_set_affinity_pid_list(target_pid, w_cpus, w_cnt) : 0;
}

int dw8_sched_pin_vk_enc_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif
#if defined(__linux__) || defined(__ANDROID__)
    int32_t tid = 0;
#if defined(SYS_gettid)
    tid = (int32_t)syscall(SYS_gettid);
#endif
    (void)pthread_setname_np(pthread_self(), "DW8_VkEnc");
    if (tid > 0) {
        __atomic_store_n(&g_vk_enc_tid, tid, __ATOMIC_RELEASE);
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_vk_enc_cpu_clk = clk;
            g_prev_vk_enc_cpu_ns = 0ull;
            __atomic_store_n(&g_has_vk_enc_clk, 1, __ATOMIC_RELEASE);
        }
    }
    int ok = 0;
    int cpu5 = get_vk_enc_cpu();
    if (cpu5 >= 0) {
        ok = try_set_affinity_pid_list(0, &cpu5, 1);
        fprintf(stderr, "[dw8_sched] DW8_VkEnc tid=%d -> CPU %d (ok=%d, workers=CPU1..4 0x1E)\n", tid, cpu5, ok);
    } else if (g_topo.perf_count > 0) {
        ok = try_set_affinity_pid_list(0, g_topo.perf_cpus, g_topo.perf_count);
    }
    if (setpriority(PRIO_PROCESS, 0, -16) != 0 &&
        setpriority(PRIO_PROCESS, 0, -10) != 0 &&
        setpriority(PRIO_PROCESS, 0, -8) != 0) {
        (void)setpriority(PRIO_PROCESS, 0, -4);
    }
    repin_oryon_runtime_threads(
        __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE),
        __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE));
    if (tid > 0) {
        dw8_sched_attach_adpf_threads(&tid, 1, DW8_ADPF_TARGET_60HZ_NS);
    }
    return ok;
#else
    return 1;
#endif
}

int dw8_sched_register_vk_enc_thread(void) {
    return dw8_sched_pin_vk_enc_thread();
}

void dw8_sched_clear_vk_enc_thread(void) {
#if defined(__linux__) || defined(__ANDROID__)
    __atomic_store_n(&g_has_vk_enc_clk, 0, __ATOMIC_RELEASE);
    g_prev_vk_enc_cpu_ns = 0ull;
#endif
    __atomic_store_n(&g_vk_enc_tid, 0, __ATOMIC_RELEASE);
}

int32_t dw8_sched_get_vk_enc_tid(void) {
    return __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
}

int dw8_sched_pin_guest_affinity(uint32_t win32_mask) {
    return dw8_sched_pin_guest_affinity_tid(0, win32_mask);
}

int dw8_sched_is_main_on_prime(void) {
    return __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
}

int dw8_sched_refresh_main_affinity(int force) {
#if defined(__linux__) || defined(__ANDROID__)
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) return 0;

    __atomic_fetch_add(&g_stat_self_heal_checks, 1ull, __ATOMIC_RELAXED);

    int split = __atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);

    update_oryon_route_if_needed(mtid, rtid, &force);

    const int main_cpu = get_primary_main_cpu();
    const int sib_cpu  = get_sibling_render_cpu();
    if (main_cpu < 0) return 0;

    cpu_set_t prime_set;
    if (!build_cpuset(&main_cpu, 1, &prime_set)) return 0;

    if (split && rtid > 0) {
        if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu)) {
            (void)try_set_affinity_pid_list((pid_t)rtid, &sib_cpu, 1);
        }
    }
    {
        int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
        int cpu5 = get_vk_enc_cpu();
        if (etid > 0 && cpu5 >= 0) {
            (void)try_set_affinity_pid_list((pid_t)etid, &cpu5, 1);
        }
    }

    if (split && mtid <= 0) {
        return 0;
    }
    pid_t prime_target_pid = (mtid > 0) ? (pid_t)mtid : 0;

    if (!is_prime_cpu_unpaused(main_cpu)) {
        if (force || __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE)) {
            int w_cpus[DW8_SCHED_MAX_CPUS];
            int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
            if (w_cnt > 0) {
                (void)try_set_affinity_pid_list(prime_target_pid, w_cpus, w_cnt);
            }
            __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        }
        return 0;
    }

    if (!force && __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE)) {
        if (g_topo.simulated) {
            return 1;
        }
        cpu_set_t cur_set;
        CPU_ZERO(&cur_set);
        if (sched_getaffinity(prime_target_pid, sizeof(cur_set), &cur_set) == 0) {
            if (CPU_EQUAL(&cur_set, &prime_set)) {
                return 1;
            }
            __atomic_fetch_add(&g_stat_misplaced_fixes, 1ull, __ATOMIC_RELAXED);
        }
    }

    if (try_set_affinity_pid_list(prime_target_pid, &main_cpu, 1)) {
        int was_prime = __atomic_exchange_n(&g_main_on_prime, 1, __ATOMIC_ACQ_REL);
        if (!was_prime) {
            __atomic_fetch_add(&g_stat_self_heal_promotes, 1ull, __ATOMIC_RELAXED);
        }
        return 1;
    }

    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    int w_cpus[DW8_SCHED_MAX_CPUS];
    int w_cnt = build_worker_cpus(w_cpus, DW8_SCHED_MAX_CPUS);
    if (w_cnt > 0) {
        (void)try_set_affinity_pid_list(prime_target_pid, w_cpus, w_cnt);
    }
    return 0;
#else
    (void)force;
    return 0;
#endif
}

/* ---- 3-Thread ADPF PerformanceHintSession & 10-Frame Self-Healing ---- */

void dw8_sched_register_adpf_hooks(const dw8_adpf_hooks_t *hooks) {
    pthread_mutex_lock(&g_adpf_lock);
    if (hooks) {
        g_adpf_hooks = *hooks;
    } else {
        memset(&g_adpf_hooks, 0, sizeof(g_adpf_hooks));
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

static int adpf_add_tid_locked(int32_t t, uint8_t prio) {
    if (t <= 0) return 0;
    for (int k = 0; k < g_adpf_tid_count; ++k) {
        if (g_adpf_tids[k] == t) {
            if (prio > g_adpf_tid_prio[k]) g_adpf_tid_prio[k] = prio;
            return 0;
        }
    }
    if (g_adpf_tid_count < DW8_ADPF_MAX_CRITICAL_THREADS) {
        g_adpf_tids[g_adpf_tid_count] = t;
        g_adpf_tid_prio[g_adpf_tid_count] = prio;
        g_adpf_tid_count++;
        return 1;
    }
    int victim = -1;
    uint8_t min_p = prio;
    for (int k = g_adpf_tid_count - 1; k >= 0; --k) {
        if (g_adpf_tid_prio[k] < min_p) {
            min_p = g_adpf_tid_prio[k];
            victim = k;
        }
    }
    if (victim >= 0) {
        g_adpf_tids[victim] = t;
        g_adpf_tid_prio[victim] = prio;
        return 1;
    }
    return 0;
}

static void adpf_sync_session_locked(int changed, int64_t initial_target_ns) {
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif
    if (g_adpf_tid_count <= 0) return;
    if (g_adpf_target_override_ns > 0) {
        g_adpf_target_ns = g_adpf_target_override_ns;
    } else if (initial_target_ns > 0 && g_adpf_session == NULL) {
        g_adpf_target_ns = initial_target_ns;
    }
    if (g_adpf_session == NULL) {
        if (g_adpf_hooks.create_session != NULL) {
            g_adpf_session = g_adpf_hooks.create_session(g_adpf_tids, g_adpf_tid_count, g_adpf_target_ns);
#ifdef __ANDROID__
            if (g_adpf_session != NULL) {
                int want_pe = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
                if (g_adpf_set_power_eff != NULL && g_adpf_set_power_eff(g_adpf_session, want_pe != 0) == 0) {
                    g_prefer_power_eff_active = want_pe;
                }
            }
#endif
        }
    } else if (changed) {
        if (g_adpf_hooks.set_threads != NULL) {
            g_adpf_hooks.set_threads(g_adpf_session, g_adpf_tids, g_adpf_tid_count);
        } else if (g_adpf_hooks.close_session != NULL && g_adpf_hooks.create_session != NULL) {
            g_adpf_hooks.close_session(g_adpf_session);
            g_adpf_session = g_adpf_hooks.create_session(g_adpf_tids, g_adpf_tid_count, g_adpf_target_ns);
        }
    }
}

void dw8_sched_attach_adpf_threads(const int32_t *extra_tids, int extra_count, int64_t initial_target_ns) {
    pthread_mutex_lock(&g_adpf_lock);
    int changed = 0;
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    if (mtid > 0) changed |= adpf_add_tid_locked(mtid, 3u);
    if (rtid > 0) changed |= adpf_add_tid_locked(rtid, 3u);
    if (etid > 0) changed |= adpf_add_tid_locked(etid, 3u);
#if defined(SYS_gettid)
    {
        int32_t self_tid = (int32_t)syscall(SYS_gettid);
        uint8_t self_p = (self_tid == mtid || self_tid == rtid || self_tid == etid) ? 3u : 2u;
        changed |= adpf_add_tid_locked(self_tid, self_p);
    }
#endif
    if (extra_tids && extra_count > 0) {
        for (int i = 0; i < extra_count; ++i) {
            uint8_t p = (extra_tids[i] == mtid || extra_tids[i] == rtid || extra_tids[i] == etid) ? 3u : 1u;
            changed |= adpf_add_tid_locked(extra_tids[i], p);
        }
    }
    adpf_sync_session_locked(changed, initial_target_ns);
    pthread_mutex_unlock(&g_adpf_lock);
}

void dw8_sched_register_worker_tid(int32_t tid) {
    pthread_once(&g_topo_once, probe_topology_once);
    const char *w_env = getenv("DW8_ADPF_WORKERS");
    if (!w_env || w_env[0] != '1') return;
#if defined(SYS_gettid)
    if (tid <= 0) tid = (int32_t)syscall(SYS_gettid);
#endif
    if (tid <= 0) return;
    pthread_mutex_lock(&g_adpf_lock);
    int changed = adpf_add_tid_locked(tid, 1u);
    if (g_adpf_session != NULL && changed) {
        adpf_sync_session_locked(changed, 0LL);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void dw8_sched_unregister_worker_tid(int32_t tid) {
    if (tid <= 0) return;
    pthread_mutex_lock(&g_adpf_lock);
    int changed = 0;
    for (int k = 0; k < g_adpf_tid_count; ++k) {
        if (g_adpf_tids[k] == tid && g_adpf_tid_prio[k] < 3u) {
            for (int j = k; j + 1 < g_adpf_tid_count; ++j) {
                g_adpf_tids[j] = g_adpf_tids[j + 1];
                g_adpf_tid_prio[j] = g_adpf_tid_prio[j + 1];
            }
            g_adpf_tid_count--;
            changed = 1;
            break;
        }
    }
    if (g_adpf_session != NULL && changed && g_adpf_tid_count > 0) {
        adpf_sync_session_locked(1, 0LL);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void dw8_sched_set_adpf_target_override(int64_t target_ns) {
    pthread_mutex_lock(&g_adpf_lock);
    g_adpf_target_override_ns = target_ns;
    if (g_adpf_session != NULL && target_ns > 0 && target_ns != g_adpf_target_ns &&
        g_adpf_hooks.update_target_work_duration != NULL) {
        g_adpf_target_ns = target_ns;
        g_adpf_hooks.update_target_work_duration(g_adpf_session, target_ns);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

int dw8_sched_get_last_adpf_rc(void) {
    return __atomic_load_n(&g_last_adpf_rc, __ATOMIC_RELAXED);
}

int64_t dw8_sched_target_ns_for_fps(int target_fps) {
    if (target_fps > 0 && target_fps <= 35) return DW8_ADPF_TARGET_30HZ_NS;
    if (target_fps <= 0)                    return DW8_ADPF_TARGET_60HZ_NS;
    if (target_fps <= 75)                   return DW8_ADPF_TARGET_60HZ_NS;
    if (target_fps <= 105)                  return DW8_ADPF_TARGET_90HZ_NS;
    if (target_fps <= 135)                  return DW8_ADPF_TARGET_120HZ_NS;
    const int64_t denom = (int64_t)target_fps * 5LL;
    int64_t scaled = (4000000000LL + (denom / 2LL)) / denom;
    return (scaled < 4000000LL) ? 4000000LL : scaled;
}

void dw8_sched_set_gpu_busy_pct(int busy_pct) {
    if (busy_pct < 0) busy_pct = 0;
    if (busy_pct > 100) busy_pct = 100;
    __atomic_store_n(&g_gpu_busy_pct, busy_pct, __ATOMIC_RELAXED);
}

void dw8_sched_set_prefer_power_efficiency(int enabled) {
    int want = enabled ? 1 : 0;
    __atomic_store_n(&g_prefer_power_eff_req, want, __ATOMIC_RELEASE);
#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
    pthread_mutex_lock(&g_adpf_lock);
    if (g_adpf_session != NULL && g_adpf_set_power_eff != NULL && g_prefer_power_eff_active != want) {
        if (g_adpf_set_power_eff(g_adpf_session, want != 0) == 0) {
            g_prefer_power_eff_active = want;
        }
    }
    pthread_mutex_unlock(&g_adpf_lock);
#endif
}

int dw8_sched_get_prefer_power_efficiency(void) {
    return __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
}

#if defined(__linux__) || defined(__ANDROID__)
static void adpf_refresh_critical_threads_locked(void) {
    if (!is_oryon_2p6() || g_adpf_session == NULL) return;

    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);

    /* Strict 3-thread frame-critical ADPF session: DW8_Main + DW8_Render + DW8_VkEnc */
    int32_t new_tids[DW8_ADPF_MAX_CRITICAL_THREADS];
    uint8_t new_prio[DW8_ADPF_MAX_CRITICAL_THREADS];
    int new_cnt = 0;
    if (mtid > 0) { new_tids[new_cnt] = mtid; new_prio[new_cnt] = 3u; ++new_cnt; }
    if (rtid > 0 && rtid != mtid) { new_tids[new_cnt] = rtid; new_prio[new_cnt] = 3u; ++new_cnt; }
    if (etid > 0 && etid != mtid && etid != rtid) { new_tids[new_cnt] = etid; new_prio[new_cnt] = 3u; ++new_cnt; }

    int changed = (new_cnt != g_adpf_tid_count);
    if (!changed) {
        for (int i = 0; i < new_cnt; ++i) {
            if (g_adpf_tids[i] != new_tids[i]) {
                changed = 1;
                break;
            }
        }
    }
    if (changed && new_cnt > 0) {
        g_adpf_tid_count = new_cnt;
        for (int i = 0; i < new_cnt; ++i) {
            g_adpf_tids[i] = new_tids[i];
            g_adpf_tid_prio[i] = new_prio[i];
        }
        adpf_sync_session_locked(1, 0LL);
    }
}
#endif

void dw8_sched_on_frame_end_v2(uint64_t wall_work_ns, uint64_t cpu_work_ns, uint64_t gpu_work_ns, int target_fps) {
    if (__atomic_load_n(&g_main_on_prime, __ATOMIC_RELAXED)) {
        __atomic_fetch_add(&g_stat_prime_frames, 1ull, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stat_fallback_frames, 1ull, __ATOMIC_RELAXED);
    }

    /* 10-frame Prime affinity self-healing check */
    uint32_t f = ++g_frame_counter;
    if ((f % DW8_SCHED_SELF_HEAL_FRAMES) == 0u) {
        (void)dw8_sched_refresh_main_affinity(0);
    }

#ifdef __ANDROID__
    pthread_once(&g_adpf_dl_once, resolve_adpf_dl_once);
#endif

    pthread_mutex_lock(&g_adpf_lock);
#if defined(__linux__) || defined(__ANDROID__)
    if ((f % 120u) == 0u) {
        adpf_refresh_critical_threads_locked();
    }
#endif
    int64_t desired_ns = (g_adpf_target_override_ns > 0)
        ? g_adpf_target_override_ns
        : dw8_sched_target_ns_for_fps(target_fps);
    if (g_adpf_session != NULL) {
#ifdef __ANDROID__
        int want_pe = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
        if (g_adpf_set_power_eff != NULL && g_prefer_power_eff_active != want_pe) {
            if (g_adpf_set_power_eff(g_adpf_session, want_pe != 0) == 0) {
                g_prefer_power_eff_active = want_pe;
            }
        }
#endif
        if (desired_ns != g_adpf_target_ns && g_adpf_hooks.update_target_work_duration != NULL) {
            g_adpf_target_ns = desired_ns;
            g_adpf_hooks.update_target_work_duration(g_adpf_session, desired_ns);
        }
        if (wall_work_ns > 0ull) {
            int64_t clamped_wall = (wall_work_ns > (uint64_t)INT64_MAX)
                ? INT64_MAX
                : (int64_t)wall_work_ns;
            uint64_t main_dt   = 0ull;
            uint64_t render_dt = 0ull;
            uint64_t enc_dt    = 0ull;
#if defined(__linux__) || defined(__ANDROID__)
            main_dt   = sample_clk_delta_ns(__atomic_load_n(&g_has_main_clk, __ATOMIC_ACQUIRE),
                                            g_main_cpu_clk, &g_prev_main_cpu_ns);
            render_dt = sample_clk_delta_ns(__atomic_load_n(&g_has_render_clk, __ATOMIC_ACQUIRE),
                                            g_render_cpu_clk, &g_prev_render_cpu_ns);
            enc_dt    = sample_clk_delta_ns(__atomic_load_n(&g_has_vk_enc_clk, __ATOMIC_ACQUIRE),
                                            g_vk_enc_cpu_clk, &g_prev_vk_enc_cpu_ns);
#endif
            uint64_t pipe_main_ns = main_dt + (render_dt / 2ull);
            uint64_t pipe_enc_ns  = enc_dt  + (render_dt / 2ull);
            uint64_t crit_cpu_ns  = (pipe_main_ns > pipe_enc_ns) ? pipe_main_ns : pipe_enc_ns;
            if (cpu_work_ns > crit_cpu_ns && cpu_work_ns <= 100000000ull) {
                crit_cpu_ns = cpu_work_ns;
            }
            int64_t actual_cpu = (crit_cpu_ns > 0ull) ? (int64_t)crit_cpu_ns : clamped_wall;
            if (main_dt > 1500000ull && actual_cpu < (int64_t)main_dt) {
                actual_cpu = (int64_t)main_dt;
            }
            int64_t actual_gpu = 0LL;
            if (gpu_work_ns > 0ull) {
                uint64_t capped_gpu = (gpu_work_ns > 100000000ull) ? 100000000ull : gpu_work_ns;
                actual_gpu = (int64_t)capped_gpu;
            } else {
                int gbusy = __atomic_load_n(&g_gpu_busy_pct, __ATOMIC_RELAXED);
                if (gbusy > 0) {
                    actual_gpu = (clamped_wall * (int64_t)gbusy) / 100LL;
                }
            }
            int64_t actual_total = (actual_gpu > clamped_wall) ? actual_gpu : clamped_wall;
            if (actual_cpu > actual_total) {
                actual_total = actual_cpu;
            }
            int reported_v2 = 0;
#ifdef __ANDROID__
            if (g_adpf_report2 && g_awork_create && g_awork_set_start_ns && g_awork_set_total_ns) {
                if (!g_adpf_work_dur) {
                    g_adpf_work_dur = g_awork_create();
                }
                if (g_adpf_work_dur) {
                    int64_t end_ns = (int64_t)monotonic_ns();
                    int64_t start_ns = (end_ns > actual_total) ? (end_ns - actual_total) : 1LL;
                    g_awork_set_start_ns(g_adpf_work_dur, start_ns);
                    g_awork_set_total_ns(g_adpf_work_dur, actual_total);
                    if (g_awork_set_cpu_ns) {
                        g_awork_set_cpu_ns(g_adpf_work_dur, actual_cpu);
                    }
                    if (g_awork_set_gpu_ns) {
                        g_awork_set_gpu_ns(g_adpf_work_dur, actual_gpu);
                    }
                    int r2_rc = g_adpf_report2(g_adpf_session, g_adpf_work_dur);
                    __atomic_store_n(&g_last_adpf_rc, r2_rc, __ATOMIC_RELAXED);
                    if (r2_rc == 0) {
                        reported_v2 = 1;
                    }
                }
            }
#endif
            if (!reported_v2 && g_adpf_hooks.report_actual_work_duration != NULL) {
                g_adpf_hooks.report_actual_work_duration(g_adpf_session, actual_total);
                reported_v2 = 1;
            }
            if (reported_v2) {
                __atomic_fetch_add(&g_stat_adpf_reps, 1ull, __ATOMIC_RELAXED);
            }
        }
    }

    /* Update 64-frame sliding window for FPS & P99 frame time */
    uint64_t now_ns = monotonic_ns();
    uint64_t period_ns = 0ull;
    if (g_sched_prev_end_ns > 0ull && now_ns > g_sched_prev_end_ns) {
        uint64_t dt_ns = now_ns - g_sched_prev_end_ns;
        if (dt_ns >= 2000000ull && dt_ns <= 250000000ull) {
            period_ns = dt_ns;
        }
    }
    g_sched_prev_end_ns = now_ns;
    if (period_ns == 0ull) {
        int eff_fps = (target_fps > 0) ? target_fps : 60;
        uint64_t target_period_ns = 1000000000ull / (uint64_t)eff_fps;
        period_ns = (wall_work_ns > target_period_ns) ? wall_work_ns : target_period_ns;
    }

    uint32_t slot = g_frame_hist_idx % DW8_SCHED_METRIC_WIN;
    g_frame_work_hist_ns[slot] = (wall_work_ns > 0ull) ? wall_work_ns : period_ns;
    g_frame_period_hist_ns[slot] = period_ns;
    g_frame_hist_idx++;
    if (g_frame_hist_count < DW8_SCHED_METRIC_WIN) {
        g_frame_hist_count++;
    }

    uint64_t sum_period = 0ull;
    uint64_t sorted_work[DW8_SCHED_METRIC_WIN];
    uint32_t n_hist = g_frame_hist_count;
    for (uint32_t i = 0; i < n_hist; ++i) {
        sum_period += g_frame_period_hist_ns[i];
        sorted_work[i] = g_frame_work_hist_ns[i];
    }
    for (uint32_t i = 1; i < n_hist; ++i) {
        uint64_t key = sorted_work[i];
        uint32_t j = i;
        while (j > 0u && sorted_work[j - 1u] > key) {
            sorted_work[j] = sorted_work[j - 1u];
            --j;
        }
        sorted_work[j] = key;
    }
    double fps_val = (sum_period > 0ull)
        ? ((double)n_hist * 1e9 / (double)sum_period)
        : (double)((target_fps > 0) ? target_fps : 60);
    uint32_t p99_idx = (n_hist > 1u) ? ((n_hist * 99u) / 100u) : 0u;
    if (p99_idx >= n_hist) p99_idx = n_hist - 1u;
    double p99_ms_val = (double)sorted_work[p99_idx] / 1e6;
    g_sched_latest_fps = fps_val;
    g_sched_latest_p99_ms = p99_ms_val;

    int should_log = 0;
    if (g_sched_last_log_ns == 0ull ||
        (now_ns > g_sched_last_log_ns && (now_ns - g_sched_last_log_ns) >= 1000000000ull)) {
        g_sched_last_log_ns = now_ns;
        should_log = 1;
    }
    int main_prime = __atomic_load_n(&g_main_on_prime, __ATOMIC_RELAXED);
    int adpf_rc = __atomic_load_n(&g_last_adpf_rc, __ATOMIC_RELAXED);
    int pe_req = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_RELAXED);
    int64_t logged_target_ns = g_adpf_target_ns > 0 ? g_adpf_target_ns : desired_ns;
    pthread_mutex_unlock(&g_adpf_lock);

    if (should_log) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "DW8Sched",
                            "fps=%.1f p99_ms=%.2f frames=%u target_ns=%lld actual_ns=%llu adpf_rc=%d main_prime=%d pe=%d",
                            fps_val, p99_ms_val, f, (long long)logged_target_ns,
                            (unsigned long long)wall_work_ns, adpf_rc, main_prime, pe_req);
#else
        if (use_sim_topology()) {
            fprintf(stderr,
                    "[DW8Sched] fps=%.1f p99_ms=%.2f frames=%u target_ns=%lld actual_ns=%llu adpf_rc=%d main_prime=%d pe=%d\n",
                    fps_val, p99_ms_val, f, (long long)logged_target_ns,
                    (unsigned long long)wall_work_ns, adpf_rc, main_prime, pe_req);
        }
#endif
    }
}

void dw8_sched_get_frame_metrics(double *out_fps, double *out_p99_ms, uint64_t *out_frames) {
    pthread_mutex_lock(&g_adpf_lock);
    if (out_fps) *out_fps = g_sched_latest_fps;
    if (out_p99_ms) *out_p99_ms = g_sched_latest_p99_ms;
    if (out_frames) *out_frames = (uint64_t)g_frame_counter;
    pthread_mutex_unlock(&g_adpf_lock);
}

void dw8_sched_on_frame_end(uint64_t frame_work_ns, int target_fps) {
    dw8_sched_on_frame_end_v2(frame_work_ns, 0ull, 0ull, target_fps);
}

/* ---- Lock-Free Bounded MPMC DW8_Rumble Ring Queue (CPU 0) ---- */

int dw8_rumble_push_ex(int32_t pad_idx, uint32_t preset_id,
                       uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms) {
    uint32_t mask = DW8_RUMBLE_RING_CAP - 1u;
    uint32_t pos = __atomic_load_n(&g_rumble_head, __ATOMIC_RELAXED);

    for (;;) {
        rumble_slot_t *slot = &g_rumble_ring[pos & mask];
        uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        int32_t diff = (int32_t)seq - (int32_t)pos;
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&g_rumble_head, &pos, pos + 1u, 1,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                slot->ev.left_motor   = left_motor;
                slot->ev.right_motor  = right_motor;
                slot->ev.duration_ms  = duration_ms;
                slot->ev.timestamp_ns = monotonic_ns();
                slot->ev.seq          = __atomic_add_fetch(&g_rumble_seq_gen, 1u, __ATOMIC_RELAXED);
                slot->ev.pad_idx      = pad_idx;
                slot->ev.preset_id    = preset_id;
                __atomic_store_n(&slot->seq, pos + 1u, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_stat_rumble_push, 1ull, __ATOMIC_RELAXED);

                __atomic_add_fetch(&g_rumble_wake_futex, 1, __ATOMIC_SEQ_CST);
#ifdef __linux__
                (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
                return 0;
            }
        } else if (diff < 0) {
            __atomic_fetch_add(&g_stat_rumble_drop, 1ull, __ATOMIC_RELAXED);
            return -1;
        } else {
            pos = __atomic_load_n(&g_rumble_head, __ATOMIC_RELAXED);
        }
    }
}

int dw8_rumble_push(uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms) {
    return dw8_rumble_push_ex(0, 0u, left_motor, right_motor, duration_ms);
}

int dw8_rumble_pop(dw8_rumble_event_t *out) {
    if (!out) return 0;
    uint32_t mask = DW8_RUMBLE_RING_CAP - 1u;
    uint32_t pos = __atomic_load_n(&g_rumble_tail, __ATOMIC_RELAXED);

    for (;;) {
        rumble_slot_t *slot = &g_rumble_ring[pos & mask];
        uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        int32_t diff = (int32_t)seq - (int32_t)(pos + 1u);
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&g_rumble_tail, &pos, pos + 1u, 1,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                *out = slot->ev;
                __atomic_store_n(&slot->seq, pos + mask + 1u, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_stat_rumble_pop, 1ull, __ATOMIC_RELAXED);
                return 1;
            }
        } else if (diff < 0) {
            return 0;
        } else {
            pos = __atomic_load_n(&g_rumble_tail, __ATOMIC_RELAXED);
        }
    }
}

static void *rumble_worker_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "DW8_Rumble");
#endif
    (void)dw8_sched_pin_role(DW8_THREAD_RUMBLE);

    while (!__atomic_load_n(&g_rumble_stop, __ATOMIC_ACQUIRE)) {
        int32_t wake_val = __atomic_load_n(&g_rumble_wake_futex, __ATOMIC_ACQUIRE);

        dw8_rumble_event_t ev;
        while (dw8_rumble_pop(&ev)) {
            if (g_rumble_handler) {
                g_rumble_handler(&ev, g_rumble_user);
            }
        }

        if (__atomic_load_n(&g_rumble_stop, __ATOMIC_ACQUIRE)) break;
#ifdef __linux__
        struct timespec timeout = { 0, 50000000L }; /* 50 ms bounded wait */
        (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAIT_PRIVATE, wake_val, &timeout, NULL, 0);
#else
        (void)wake_val;
        struct timespec ts = { 0, 4000000L };
        nanosleep(&ts, NULL);
#endif
    }
    return NULL;
}

int dw8_rumble_start_worker(dw8_rumble_handler_fn handler, void *user) {
    pthread_mutex_lock(&g_rumble_wlock);
    if (g_rumble_running) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return 0;
    }
    rumble_ring_reset();
    g_rumble_handler = handler;
    g_rumble_user    = user;
    __atomic_store_n(&g_rumble_stop, 0, __ATOMIC_RELEASE);

    int rc = pthread_create(&g_rumble_thread, NULL, rumble_worker_main, NULL);
    if (rc != 0) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return -1;
    }
    g_rumble_running = 1;
    pthread_mutex_unlock(&g_rumble_wlock);
    return 0;
}

void dw8_rumble_stop_worker(void) {
    pthread_mutex_lock(&g_rumble_wlock);
    if (!g_rumble_running) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return;
    }
    __atomic_store_n(&g_rumble_stop, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_rumble_wake_futex, 1, __ATOMIC_SEQ_CST);
#ifdef __linux__
    (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#endif
    pthread_join(g_rumble_thread, NULL);
    g_rumble_running = 0;
    g_rumble_handler = NULL;
    g_rumble_user    = NULL;
    pthread_mutex_unlock(&g_rumble_wlock);
}
