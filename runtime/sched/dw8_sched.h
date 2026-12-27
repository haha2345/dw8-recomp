/*
 * runtime/sched/dw8_sched.h
 *
 * Qualcomm SM8850P Oryon 2+6 heterogeneous scheduler, Android 16 3-thread ADPF
 * PerformanceHintSession + AWorkDuration v2, 10-frame Prime affinity self-healing,
 * and lock-free DW8_Rumble ring queue for Lenovo Legion Y700 Gen 5 (TB323FU).
 *
 * Oryon 2+6 static/default partitioning (zero Silver cores):
 *   - CPU 7 (0x80): DW8_Main (PRIO_PROCESS = -4, 10-frame self-healing)
 *   - CPU 6 (0x40): DW8_Render (PRIO_PROCESS = -4)
 *   - CPU 5 (0x20): DW8_VkEnc (16 MiB lock-free SPSC Vulkan encoder)
 *   - CPU 1..4 (0x1E): VCOMP OpenMP + VFS/FFmpeg + PSO compile workers
 *   - CPU 0 (0x01): ART / DW8_Rumble / DW8_Telemetry poller (200-500 ms)
 */
#ifndef DW8_SCHED_H
#define DW8_SCHED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_SCHED_MAX_CPUS            64

/* SM8850P Oryon 2+6 cluster & role masks */
#define DW8_ORYON_MASK_ART_BG         0x01u  /* CPU 0: ART / Rumble / Telemetry */
#define DW8_ORYON_MASK_WORKERS        0x1Eu  /* CPU 1..4: VCOMP + VFS/FFmpeg + PSO */
#define DW8_ORYON_MASK_VK_ENC         0x20u  /* CPU 5: DW8_VkEnc */
#define DW8_ORYON_MASK_PERF           0x3Fu  /* CPU 0..5: Perf cluster */
#define DW8_ORYON_MASK_RENDER         0x40u  /* CPU 6: DW8_Render */
#define DW8_ORYON_MASK_MAIN           0x80u  /* CPU 7: DW8_Main */
#define DW8_ORYON_MASK_PRIME          0xC0u  /* CPU 6..7: Prime cluster */

/* ADPF target frame work budgets (120 Hz 2:1 pacing -> 60 FPS @ 13.33 ms) */
#define DW8_ADPF_TARGET_120HZ_NS       6666667LL  /*  6.67 ms (8.33 ms * 0.80) */
#define DW8_ADPF_TARGET_90HZ_NS        8888889LL  /*  8.89 ms (11.11 ms * 0.80) */
#define DW8_ADPF_TARGET_60HZ_NS       13333333LL  /* 13.33 ms (16.67 ms * 0.80, 120 Hz 2:1) */
#define DW8_ADPF_TARGET_ECO_60HZ_NS   15400000LL  /* 15.40 ms (Eco-ADPF thermal/power nudge) */
#define DW8_ADPF_TARGET_30HZ_NS       28000000LL  /* 28.00 ms */

/* Prime self-healing cadence */
#define DW8_SCHED_SELF_HEAL_FRAMES    10u

/* Lock-free DW8_Rumble ring queue capacity (power of 2) */
#define DW8_RUMBLE_RING_CAP           64u

typedef enum {
    DW8_THREAD_MAIN = 0,
    DW8_THREAD_RENDER,
    DW8_THREAD_VK_ENC,
    DW8_THREAD_VCOMP,
    DW8_THREAD_VFS,
    DW8_THREAD_FFMPEG,
    DW8_THREAD_PSO,
    DW8_THREAD_AUDIO,
    DW8_THREAD_RUMBLE,
    DW8_THREAD_TELEMETRY,
    DW8_THREAD_BACKGROUND
} dw8_thread_role_t;

typedef struct {
    int           probed;
    int           heterogeneous;
    int           simulated;
    int           total_online;
    int           prime_cpus[DW8_SCHED_MAX_CPUS];
    int           prime_count;
    int           perf_cpus[DW8_SCHED_MAX_CPUS];
    int           perf_count;
    unsigned long prime_khz;
    unsigned long perf_khz;
    uint32_t      prime_mask;
    uint32_t      perf_mask;
} dw8_cpu_topo_t;

typedef struct {
    void *(*create_session)(const int32_t *tids, int count, int64_t target_ns);
    void  (*report_actual_work_duration)(void *session, int64_t actual_ns);
    void  (*update_target_work_duration)(void *session, int64_t target_ns);
    void  (*set_threads)(void *session, const int32_t *tids, int count);
    void  (*close_session)(void *session);
} dw8_adpf_hooks_t;

typedef struct {
    uint64_t prime_residency_frames;
    uint64_t fallback_frames;
    uint64_t self_heal_checks;
    uint64_t self_heal_promotions;
    uint64_t misplaced_fixes;
    uint64_t adpf_reports;
    uint64_t rumble_pushed;
    uint64_t rumble_popped;
    uint64_t rumble_dropped;
    int      main_on_prime;
    int      adpf_active;
    int      adpf_thread_count;
    int      prefer_power_efficiency;
    int64_t  adpf_target_ns;
} dw8_sched_stats_t;

typedef struct {
    uint16_t left_motor;
    uint16_t right_motor;
    uint32_t duration_ms;
    uint64_t timestamp_ns;
    uint32_t seq;
    int32_t  pad_idx;
    uint32_t preset_id;
} dw8_rumble_event_t;

typedef void (*dw8_rumble_handler_fn)(const dw8_rumble_event_t *ev, void *user);

/* Oryon 2+6 dynamic cluster routing modes */
typedef enum {
    DW8_ORYON_ROUTE_PRIME  = 0, /* Main->CPU7, Render->CPU6, VkEnc->CPU5, Workers->CPU1..4, BG->CPU0 */
    DW8_ORYON_ROUTE_PERF   = 1, /* Main->CPU5, Render->CPU4, Workers->CPU1..3+6..7, BG->CPU0 */
    DW8_ORYON_ROUTE_HYBRID = 2  /* Main->CPU7, Render->CPU5, Workers->CPU1..4+6, BG->CPU0 */
} dw8_oryon_route_t;

/* Lifecycle & topology discovery */
int      dw8_sched_init(void);
void     dw8_sched_shutdown(void);
void     dw8_sched_get_topology(dw8_cpu_topo_t *out);
void     dw8_sched_get_stats(dw8_sched_stats_t *out);
int      dw8_sched_get_oryon_route(void);
uint32_t dw8_sched_get_role_cpu_mask(dw8_thread_role_t role);

/* Thread affinity & priority pinning */
int     dw8_sched_pin_role(dw8_thread_role_t role);
int     dw8_sched_pin_role_tid(int32_t tid, dw8_thread_role_t role);
int     dw8_sched_pin_main_thread(void);
int     dw8_sched_register_render_thread(void);
int     dw8_sched_pin_render_thread(void);
int     dw8_sched_pin_vk_enc_thread(void);
int     dw8_sched_register_vk_enc_thread(void);
void    dw8_sched_clear_vk_enc_thread(void);
int32_t dw8_sched_get_vk_enc_tid(void);
int     dw8_sched_pin_guest_affinity(uint32_t win32_mask);
int     dw8_sched_pin_guest_affinity_tid(int32_t tid, uint32_t win32_mask);
int     dw8_sched_is_main_on_prime(void);
int     dw8_sched_refresh_main_affinity(int force);

/* 3-Thread ADPF PerformanceHintSession integration & 10-frame Prime self-healing */
void    dw8_sched_register_adpf_hooks(const dw8_adpf_hooks_t *hooks);
void    dw8_sched_attach_adpf_threads(const int32_t *extra_tids, int extra_count, int64_t initial_target_ns);
void    dw8_sched_register_worker_tid(int32_t tid);
void    dw8_sched_unregister_worker_tid(int32_t tid);
void    dw8_sched_shutdown_adpf(void);
void    dw8_sched_set_adpf_target_override(int64_t target_ns);
int64_t dw8_sched_target_ns_for_fps(int target_fps);
void    dw8_sched_set_gpu_busy_pct(int busy_pct);
void    dw8_sched_set_prefer_power_efficiency(int enabled);
int     dw8_sched_get_prefer_power_efficiency(void);
int     dw8_sched_get_last_adpf_rc(void);
void    dw8_sched_on_frame_end_v2(uint64_t wall_work_ns, uint64_t cpu_work_ns, uint64_t gpu_work_ns, int target_fps);
void    dw8_sched_on_frame_end(uint64_t frame_work_ns, int target_fps);
void    dw8_sched_get_frame_metrics(double *out_fps, double *out_p99_ms, uint64_t *out_frames);

/* Lock-free CPU 0 DW8_Rumble ring queue & worker */
int  dw8_rumble_push(uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms);
int  dw8_rumble_push_ex(int32_t pad_idx, uint32_t preset_id,
                        uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms);
int  dw8_rumble_pop(dw8_rumble_event_t *out);
int  dw8_rumble_start_worker(dw8_rumble_handler_fn handler, void *user);
void dw8_rumble_stop_worker(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_SCHED_H */
