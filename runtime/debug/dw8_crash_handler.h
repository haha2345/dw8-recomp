/*
 * runtime/debug/dw8_crash_handler.h
 *
 * -ffixed-x28-safe async-signal-safe crash handler, SIGRTMIN+2 watchdog with
 * 8 exemption classes, and crash/hang injection helpers.
 *
 * ABI NOTE: Must be compiled WITHOUT -ffixed-x28 (belongs to dw8recomp,
 * never dw8_runtime). Never dereferences dw8_x28_base or calls SEH.
 */
#ifndef DW8_CRASH_HANDLER_H
#define DW8_CRASH_HANDLER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Watchdog exemption bitmask (9 classes: SPEC §9.2.2 + M2.8 RT-10 + Batch 0 BugBundle) */
typedef enum {
    DW8_WD_EXEMPT_NONE         = 0u,
    DW8_WD_EXEMPT_PAUSED       = 1u << 0, /* App backgrounded / user pause (no cap) */
    DW8_WD_EXEMPT_SURFACE_LOST = 1u << 1, /* ANativeWindow destroyed/recreating (no cap) */
    DW8_WD_EXEMPT_VFS_EXTRACT  = 1u << 2, /* Initial asset/cache extraction (no cap) */
    DW8_WD_EXEMPT_PSO_PREWARM  = 1u << 3, /* PSO prewarm compile (hard cap <= 60 s) */
    DW8_WD_EXEMPT_FMV_PLAYING  = 1u << 4, /* HD FMV playback active (no cap) */
    DW8_WD_EXEMPT_SAVE_IO      = 1u << 5, /* Atomic save / backup mirror (hard cap <= 10 s) */
    DW8_WD_EXEMPT_DRS_RESIZE   = 1u << 6, /* DRS RT resize / drain (hard cap <= 5 s) */
    DW8_WD_EXEMPT_MEM_RECLAIM  = 1u << 7, /* Level-transition memory reclaim (hard cap <= 5 s) */
    DW8_WD_EXEMPT_BUG_BUNDLE   = 1u << 8  /* L3+R3 BugBundle atomic snapshot (hard cap <= 3 s) */
} dw8_wd_exempt_t;

#define DW8_WD_EXEMPT_BIT_COUNT 9
#define DW8_WD_EXEMPT_ALL_MASK  0x1FFu

#define DW8_WD_SLOT_MAIN    0
#define DW8_WD_SLOT_RENDER  1
#define DW8_WD_SLOT_VK_ENC  2
#define DW8_WD_SLOT_COUNT   3

/* Watchdog runtime signal & API */
int      dw8_watchdog_signum(void); /* SIGRTMIN + 2, verified <= SIGRTMAX */
void     dw8_watchdog_heartbeat(int thread_slot);
void     dw8_watchdog_set_exempt(uint32_t mask, int enable);
uint32_t dw8_watchdog_get_effective_exempt(void);
int      dw8_watchdog_start(uint32_t poll_ms, uint32_t stall_ms); /* defaults 250ms / 2000ms */
void     dw8_watchdog_stop(void);
void     dw8_watchdog_set_exempt_cap_ms_for_test(uint32_t exempt_bit, uint64_t cap_ms);

/* Crash handler lifecycle & thread registration */
int      dw8_crash_handler_init(const char *diag_dir, const char *build_id_hex);
void     dw8_crash_handler_shutdown(void);
void     dw8_crash_register_own_thread(const char *thread_name);

/* Lock-free context & ring breadcrumbs */
typedef struct {
    long     tid;
    char     name[32];
    uint32_t guest_eip;
    uint32_t guest_esp;
    uint32_t has_active_cpu;
} dw8_thread_cpu_snap_t;

void     dw8_crash_set_guest_mem_base(void *mem_base);
void    *dw8_crash_get_guest_mem_base(void);
void     dw8_crash_set_telemetry_source_str(const char *src_name);
void     dw8_crash_set_active_cpu(void *cpu_ptr);
void    *dw8_crash_get_active_cpu(void);
void     dw8_crash_update_game_snapshot(uint32_t frame, uint32_t world_va, uint32_t col_va);
void     dw8_crash_get_game_snapshot(uint32_t *out_frame, uint32_t *out_world_va, uint32_t *out_col_va);
uint32_t dw8_crash_snapshot_threads(dw8_thread_cpu_snap_t *out_snaps, uint32_t max_snaps);
void     dw8_crash_record_vfs_open(uint32_t linkdata_id);
void     dw8_crash_record_gfx_op(uint32_t op_tag, uint32_t arg0, uint32_t arg1);
void     dw8_crash_register_vk_breadcrumbs(const void *gpu_slots, uint32_t slot_count,
                                           const void *cpu_draw_ring, uint32_t draw_ring_cap);

/* Lock-free SEH signal-trampoline bridge (RT-C02: zero -ffixed-x28 / libsigchain-safe) */
typedef struct {
    int      sig;
    int      si_code;
    uint32_t fault_guest_va;
    uint32_t access_type;    /* 0 = read, 1 = write, 8 = execute */
    uint64_t orig_host_pc;
    uint64_t orig_host_sp;
} dw8_seh_sig_handoff_t;

void     dw8_crash_register_seh_recovery_stub(uintptr_t stub_pc);
void     dw8_crash_publish_safeseh_snapshot(const uint32_t *sorted_vas, uint32_t count, int enabled);
void     dw8_crash_set_seh_frame_top(void *frame_top);
void    *dw8_crash_get_seh_frame_top(void);
int      dw8_crash_is_seh_tramp_active(void);
int      dw8_crash_consume_seh_handoff(dw8_seh_sig_handoff_t *out);
void     dw8_crash_clear_seh_tramp_active(void);
void     dw8_crash_reload_seh_trampoline_env(void);

/* Crash / hang injection helper: segv | abrt | abort | hang | x28_poison */
int      dw8_crash_inject(const char *mode);

#ifdef __cplusplus
}
#endif

#endif /* DW8_CRASH_HANDLER_H */
