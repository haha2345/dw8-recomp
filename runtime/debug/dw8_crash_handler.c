/*
 * runtime/debug/dw8_crash_handler.c
 *
 * -ffixed-x28-safe async-signal-safe crash handler & SIGRTMIN+2 watchdog.
 *
 * HARD RULES:
 *  - Compile WITHOUT -ffixed-x28 (verified by #error below & check_x28_abi.py)
 *  - Compile with -Werror=frame-larger-than=4096
 *  - Zero malloc, zero locks, zero stdio inside signal handlers
 *  - Zero reference to dw8_x28_base / DW8_PTR / rd32 / wr32 / SEH
 *  - TBI-aware untagging ((uintptr_t)p & 0x00FFFFFFFFFFFFFFull)
 *  - Chained fatal delivery (g_old_act[NSIG] -> libsigchain/tombstoned -> SIG_DFL+tgkill)
 */
#ifdef DW8_USE_FIXED_X28
#error "Must compile without -ffixed-x28"
#endif

#define _GNU_SOURCE
#include "dw8_crash_handler.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define DW8_SIGALTSTACK_BYTES  65536u
#define DW8_GUEST_HEAP_END     0x80000000ull
#define DW8_GUEST_WINDOW_END   0x100000000ull
#define DW8_GUEST_TIB_LO       0x00010000u
#define DW8_GUEST_TIB_HI       0x00100000u
#define DW8_GUEST_TEXT_LO      0x00401000u
#define DW8_GUEST_TEXT_HI      0x009D3000u
#define DW8_GUEST_STACK_LO     0x0E800000u
#define DW8_GUEST_STACK_HI     0x10000000u
#define DW8_CRASH_SAFESEH_CAP  4096u
#define DW8_CRASH_SEH_MAX_HOP  64
#define DW8_TBI_MASK           0x00FFFFFFFFFFFFFFull
#define DW8_FP_MAX_FRAMES      64
#define DW8_VFS_RING_CAP       32u
#define DW8_GFX_RING_CAP       64u
#define DW8_MAX_TRACKED_THRDS  64
#define DW8_EMIT_BUF_BYTES     2048u

#define DW8_WD_DEFAULT_POLL_MS   250u
#define DW8_WD_DEFAULT_STALL_MS  2000u

#define DW8_WD_CAP_PSO_PREWARM_NS (60ull * 1000000000ull)
#define DW8_WD_CAP_SAVE_IO_NS     (10ull * 1000000000ull)
#define DW8_WD_CAP_DRS_RESIZE_NS  (5ull  * 1000000000ull)
#define DW8_WD_CAP_MEM_RECLAIM_NS (5ull  * 1000000000ull)
#define DW8_WD_CAP_BUG_BUNDLE_NS  (3ull  * 1000000000ull)

/* Plain 160-byte CPU view matching runtime/core/cpu.h prefix (verified by _Static_assert in dw8_abi.h & test) */
typedef struct {
    union { uint64_t eax_slot; uint32_t eax; };
    union { uint64_t ecx_slot; uint32_t ecx; };
    union { uint64_t edx_slot; uint32_t edx; };
    union { uint64_t ebx_slot; uint32_t ebx; };
    union { uint64_t esp_slot; uint32_t esp; };
    union { uint64_t ebp_slot; uint32_t ebp; };
    union { uint64_t esi_slot; uint32_t esi; };
    union { uint64_t edi_slot; uint32_t edi; };
    uint32_t eip;
    uint32_t df;
    uint32_t eflags_cache;
    int32_t  fpu_top;
    uint32_t fpu_sw;
    uint32_t fs_base;
    uint16_t fpu_cw_xor;
    uint16_t fpu_tw;
    uint32_t mxcsr_xor;
    union {
        double st[8];
        double fpu_st[8];
    };
} dw8_cpu_view_t;
_Static_assert(sizeof(dw8_cpu_view_t) == 160u, "dw8_cpu_view_t prefix must be 160 bytes");

typedef struct {
    uint32_t op_tag;
    uint32_t arg0;
    uint32_t arg1;
} dw8_gfx_op_entry_t;

typedef struct {
    uint32_t frame_stage;
    uint32_t pass_rt_mask;
    uint32_t last_vs_hash32;
    uint32_t last_ps_hash32_or_draws;
} dw8_vk_bc_slot_view_t;

typedef struct {
    long         tid;
    uintptr_t    stack_lo;
    uintptr_t    stack_hi;
    void        *active_cpu;
    char         name[32];
} dw8_tracked_thread_t;

/* Signal-safe global state (accessed via __atomic_* builtins) */
static int                   g_crash_inited = 0;
static int                   g_crash_disabled = 0;
static int                   g_wd_disabled = 0;
static int                   g_diag_dir_fd = -1;
static char                  g_diag_dir[512];
static char                  g_build_id[96];

static uint8_t              *g_mem_base = NULL;
static const char           *g_tel_src_str = "UNKNOWN";

static _Thread_local void     *g_tls_active_cpu = NULL;
static _Thread_local int       g_tls_tracked_slot = -1;
static _Thread_local uintptr_t g_tls_stack_lo = 0;
static _Thread_local uintptr_t g_tls_stack_hi = 0;
static _Thread_local char      g_tls_thread_name[32] = "unknown";
static _Thread_local int       g_tls_in_fatal = 0;
static _Thread_local int       g_tls_in_hang = 0;
static _Thread_local void     *g_tls_altstack_mem = NULL;
static _Thread_local void     *g_tls_crash_seh_top = NULL;
static _Thread_local int       g_tls_seh_tramp_active = 0;
static _Thread_local dw8_seh_sig_handoff_t g_tls_seh_handoff;

/* Lock-free SEH recovery stub & SafeSEH snapshot state (RT-C02) */
static uintptr_t               g_seh_recovery_stub_pc = 0u;
static int                     g_seh_trampoline_enabled = 1;
static uint32_t                g_crash_safeseh_seq = 0u; /* odd = writer active */
static uint32_t                g_crash_safeseh_vas[DW8_CRASH_SAFESEH_CAP];
static uint32_t                g_crash_safeseh_count = 0u;
static int                     g_crash_safeseh_enabled = 0;
static pthread_key_t           g_altstack_key;
static pthread_once_t          g_altstack_key_once = PTHREAD_ONCE_INIT;
static int                     g_altstack_key_ok = 0;

static dw8_tracked_thread_t  g_tracked[DW8_MAX_TRACKED_THRDS];
static uint32_t              g_tracked_count = 0u;

/* Game snapshot & lock-free breadcrumb rings */
static uint32_t              g_snap_frame = 0u;
static uint32_t              g_snap_world_va = 0u;
static uint32_t              g_snap_col_va = 0u;

static uint32_t              g_vfs_ring[DW8_VFS_RING_CAP];
static uint32_t              g_vfs_head = 0u;

static dw8_gfx_op_entry_t    g_gfx_ring[DW8_GFX_RING_CAP];
static uint32_t              g_gfx_head = 0u;

static const void           *g_vk_gpu_slots = NULL;
static uint32_t              g_vk_gpu_slot_count = 0u;
static const void           *g_vk_cpu_draw_ring = NULL;
static uint32_t              g_vk_cpu_draw_cap = 0u;

/* Saved old signal actions for chaining */
static struct sigaction      g_old_act[NSIG];
static int                   g_installed_sigs[8];
static int                   g_installed_sig_count = 0;
static int                   g_installed_wd_sig = -1;

/* Watchdog state */
static uint64_t              g_wd_hb_ns[DW8_WD_SLOT_COUNT];
static long                  g_wd_slot_tid[DW8_WD_SLOT_COUNT];
static uint32_t              g_wd_exempt_mask = 0u;
static uint64_t              g_wd_exempt_enter_ns[DW8_WD_EXEMPT_BIT_COUNT];
static uint64_t              g_wd_exempt_cap_ns[DW8_WD_EXEMPT_BIT_COUNT] = {
    0ull,
    0ull,
    0ull,
    DW8_WD_CAP_PSO_PREWARM_NS,
    0ull,
    DW8_WD_CAP_SAVE_IO_NS,
    DW8_WD_CAP_DRS_RESIZE_NS,
    DW8_WD_CAP_MEM_RECLAIM_NS,
    DW8_WD_CAP_BUG_BUNDLE_NS
};
static uint32_t              g_wd_poll_ms = DW8_WD_DEFAULT_POLL_MS;
static uint32_t              g_wd_stall_ms = DW8_WD_DEFAULT_STALL_MS;
static int                   g_wd_stop = 0;
static pthread_t             g_wd_thread;
static int                   g_wd_running = 0;
static pthread_mutex_t       g_init_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Static dump emitter (guarded by spinlock-free atomic flag; never blocks) */
static int                   g_emit_busy = 0;
static char                  g_emit_buf[DW8_EMIT_BUF_BYTES];
static size_t                g_emit_pos = 0u;
static int                   g_emit_fd = -1;

/* ---------- Helpers (async-signal-safe) ---------- */

static uint64_t crash_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static long get_tid_safe(void) {
    return (long)syscall(SYS_gettid);
}

static uintptr_t untag_ptr(const void *p) {
    return ((uintptr_t)p) & DW8_TBI_MASK;
}

static size_t str_len_safe(const char *s) {
    if (!s) return 0u;
    size_t n = 0u;
    while (s[n] != '\0') n++;
    return n;
}

static void write_all_safe(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
}

typedef struct {
    int    fd;
    char  *buf;
    size_t cap;
    size_t pos;
} emit_ctx_t;

static void emit_flush(emit_ctx_t *e) {
    if (e->pos > 0u && e->fd >= 0) {
        write_all_safe(e->fd, e->buf, e->pos);
        e->pos = 0u;
    }
}

static void emit_ch(emit_ctx_t *e, char c) {
    if (e->pos >= e->cap) emit_flush(e);
    e->buf[e->pos++] = c;
}

static void emit_str(emit_ctx_t *e, const char *s) {
    if (!s) s = "(null)";
    while (*s != '\0') emit_ch(e, *s++);
}

static void emit_hex64(emit_ctx_t *e, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    emit_ch(e, '0');
    emit_ch(e, 'x');
    for (int i = 60; i >= 0; i -= 4) {
        emit_ch(e, hex[(v >> i) & 0xFu]);
    }
}

static void emit_hex32(emit_ctx_t *e, uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    emit_ch(e, '0');
    emit_ch(e, 'x');
    for (int i = 28; i >= 0; i -= 4) {
        emit_ch(e, hex[(v >> i) & 0xFu]);
    }
}

static void emit_dec_u64(emit_ctx_t *e, uint64_t v) {
    char tmp[24];
    int i = 0;
    if (v == 0ull) {
        emit_ch(e, '0');
        return;
    }
    while (v > 0ull && i < 24) {
        tmp[i++] = (char)('0' + (v % 10ull));
        v /= 10ull;
    }
    while (i > 0) emit_ch(e, tmp[--i]);
}

static void emit_dec_i64(emit_ctx_t *e, int64_t v) {
    if (v < 0) {
        emit_ch(e, '-');
        emit_dec_u64(e, (uint64_t)(-(v + 1)) + 1ull);
    } else {
        emit_dec_u64(e, (uint64_t)v);
    }
}

static void build_filename(char *out, size_t cap, const char *prefix, uint64_t ts_ns, const char *ext) {
    size_t pos = 0u;
    size_t plen = str_len_safe(prefix);
    size_t elen = str_len_safe(ext);
    char num[24];
    int ni = 0;
    if (ts_ns == 0ull) {
        num[ni++] = '0';
    } else {
        uint64_t v = ts_ns;
        while (v > 0ull && ni < 24) {
            num[ni++] = (char)('0' + (v % 10ull));
            v /= 10ull;
        }
    }
    for (size_t i = 0u; i < plen && pos + 1u < cap; ++i) out[pos++] = prefix[i];
    for (int i = ni - 1; i >= 0 && pos + 1u < cap; --i) out[pos++] = num[i];
    for (size_t i = 0u; i < elen && pos + 1u < cap; ++i) out[pos++] = ext[i];
    out[pos] = '\0';
}

static int lookup_thread_info(long tid, uintptr_t *out_lo, uintptr_t *out_hi, const char **out_name) {
    if (tid == get_tid_safe() && g_tls_stack_lo != 0u && g_tls_stack_hi > g_tls_stack_lo) {
        if (out_lo) *out_lo = g_tls_stack_lo;
        if (out_hi) *out_hi = g_tls_stack_hi;
        if (out_name) *out_name = g_tls_thread_name;
        return 1;
    }
    uint32_t cnt = __atomic_load_n(&g_tracked_count, __ATOMIC_ACQUIRE);
    if (cnt > DW8_MAX_TRACKED_THRDS) cnt = DW8_MAX_TRACKED_THRDS;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (__atomic_load_n(&g_tracked[i].tid, __ATOMIC_ACQUIRE) == tid) {
            if (out_lo) *out_lo = g_tracked[i].stack_lo;
            if (out_hi) *out_hi = g_tracked[i].stack_hi;
            if (out_name) *out_name = g_tracked[i].name;
            return 1;
        }
    }
    if (out_lo) *out_lo = 0u;
    if (out_hi) *out_hi = 0u;
    if (out_name) *out_name = g_tls_thread_name;
    return 0;
}

static void emit_fp_backtrace(emit_ctx_t *e, uintptr_t pc, uintptr_t fp,
                              uintptr_t stack_lo, uintptr_t stack_hi) {
    emit_str(e, "backtrace:\n");
    emit_str(e, "  #0 pc ");
    emit_hex64(e, (uint64_t)pc);
    emit_ch(e, '\n');

    if (fp == 0u || stack_lo == 0u || stack_hi <= stack_lo) return;

    int depth = 1;
    uintptr_t cur = fp;
    while (depth < DW8_FP_MAX_FRAMES && cur != 0u) {
        if ((cur & 0x7u) != 0u) break;
        uintptr_t ucur = untag_ptr((const void *)cur);
        if (ucur < stack_lo || ucur + 2u * sizeof(uintptr_t) > stack_hi) break;
        const uintptr_t *frame = (const uintptr_t *)cur;
        uintptr_t next_fp = frame[0];
        uintptr_t ret_pc = frame[1];
        if (ret_pc == 0u) break;
        emit_str(e, "  #");
        emit_dec_u64(e, (uint64_t)depth);
        emit_str(e, " pc ");
        emit_hex64(e, (uint64_t)ret_pc);
        emit_ch(e, '\n');
        if (untag_ptr((const void *)next_fp) <= ucur) break;
        cur = next_fp;
        depth++;
    }
}

static void emit_cpu_snapshot(emit_ctx_t *e) {
    const dw8_cpu_view_t *c = (const dw8_cpu_view_t *)__atomic_load_n(&g_tls_active_cpu, __ATOMIC_RELAXED);
    if (!c) {
        emit_str(e, "guest_cpu: (none)\n");
        return;
    }
    emit_str(e, "guest_cpu:\n");
    emit_str(e, "  eax="); emit_hex32(e, c->eax);
    emit_str(e, " ecx="); emit_hex32(e, c->ecx);
    emit_str(e, " edx="); emit_hex32(e, c->edx);
    emit_str(e, " ebx="); emit_hex32(e, c->ebx);
    emit_ch(e, '\n');
    emit_str(e, "  esp="); emit_hex32(e, c->esp);
    emit_str(e, " ebp="); emit_hex32(e, c->ebp);
    emit_str(e, " esi="); emit_hex32(e, c->esi);
    emit_str(e, " edi="); emit_hex32(e, c->edi);
    emit_ch(e, '\n');
    emit_str(e, "  eip="); emit_hex32(e, c->eip);
    emit_str(e, " fpu_top="); emit_dec_i64(e, (int64_t)c->fpu_top);
    emit_str(e, " fpu_sw="); emit_hex32(e, c->fpu_sw);
    {
        uint32_t efl = c->eflags_cache;
        emit_str(e, " flags=");
        emit_dec_u64(e, (efl & 1u) ? 1u : 0u);
        emit_dec_u64(e, ((efl >> 6) & 1u) ? 1u : 0u);
        emit_dec_u64(e, ((efl >> 7) & 1u) ? 1u : 0u);
        emit_dec_u64(e, ((efl >> 11) & 1u) ? 1u : 0u);
    }
    emit_ch(e, '\n');
}

static void emit_game_and_breadcrumbs(emit_ctx_t *e) {
    emit_str(e, "game_snapshot: frame=");
    emit_dec_u64(e, __atomic_load_n(&g_snap_frame, __ATOMIC_RELAXED));
    emit_str(e, " world_va=");
    emit_hex32(e, __atomic_load_n(&g_snap_world_va, __ATOMIC_RELAXED));
    emit_str(e, " col_va=");
    emit_hex32(e, __atomic_load_n(&g_snap_col_va, __ATOMIC_RELAXED));
    emit_ch(e, '\n');

    /* Last 32 VFS/LINKDATA IDs */
    uint32_t vhead = __atomic_load_n(&g_vfs_head, __ATOMIC_RELAXED);
    uint32_t vcnt = (vhead < DW8_VFS_RING_CAP) ? vhead : DW8_VFS_RING_CAP;
    emit_str(e, "vfs_recent(");
    emit_dec_u64(e, vcnt);
    emit_str(e, "):");
    for (uint32_t i = 0u; i < vcnt; ++i) {
        uint32_t idx = (vhead - vcnt + i) % DW8_VFS_RING_CAP;
        emit_ch(e, ' ');
        emit_hex32(e, __atomic_load_n(&g_vfs_ring[idx], __ATOMIC_RELAXED));
    }
    emit_ch(e, '\n');

    /* Last 64 GFX ops */
    uint32_t ghead = __atomic_load_n(&g_gfx_head, __ATOMIC_RELAXED);
    uint32_t gcnt = (ghead < DW8_GFX_RING_CAP) ? ghead : DW8_GFX_RING_CAP;
    emit_str(e, "gfx_recent(");
    emit_dec_u64(e, gcnt);
    emit_str(e, "):\n");
    for (uint32_t i = 0u; i < gcnt; ++i) {
        uint32_t idx = (ghead - gcnt + i) % DW8_GFX_RING_CAP;
        emit_str(e, "  op="); emit_hex32(e, g_gfx_ring[idx].op_tag);
        emit_str(e, " a0="); emit_hex32(e, g_gfx_ring[idx].arg0);
        emit_str(e, " a1="); emit_hex32(e, g_gfx_ring[idx].arg1);
        emit_ch(e, '\n');
    }

    /* Optional Vulkan breadcrumbs */
    const dw8_vk_bc_slot_view_t *slots =
        (const dw8_vk_bc_slot_view_t *)__atomic_load_n(&g_vk_gpu_slots, __ATOMIC_ACQUIRE);
    uint32_t scnt = __atomic_load_n(&g_vk_gpu_slot_count, __ATOMIC_ACQUIRE);
    if (slots && scnt > 0u) {
        uint32_t show = (scnt > 8u) ? 8u : scnt;
        emit_str(e, "vk_breadcrumbs:\n");
        for (uint32_t i = 0u; i < show; ++i) {
            emit_str(e, "  slot["); emit_dec_u64(e, i);
            emit_str(e, "] fs="); emit_hex32(e, slots[i].frame_stage);
            emit_str(e, " rt="); emit_hex32(e, slots[i].pass_rt_mask);
            emit_str(e, " vs="); emit_hex32(e, slots[i].last_vs_hash32);
            emit_str(e, " ps="); emit_hex32(e, slots[i].last_ps_hash32_or_draws);
            emit_ch(e, '\n');
        }
    }
}

static void write_dump_common(const char *kind, const char *file_prefix,
                              int sig, const siginfo_t *info, const void *uctx) {
    int dir_fd = g_diag_dir_fd;
    if (dir_fd < 0) return;

    int expected = 0;
    char local_fallback[256];
    emit_ctx_t e;
    int using_static = __atomic_compare_exchange_n(&g_emit_busy, &expected, 1, 0,
                                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (using_static) {
        g_emit_pos = 0u;
        e.buf = g_emit_buf;
        e.cap = sizeof(g_emit_buf);
        e.pos = 0u;
    } else {
        e.buf = local_fallback;
        e.cap = sizeof(local_fallback);
        e.pos = 0u;
    }

    uint64_t ts_ns = crash_mono_ns();
    char fname[96];
    build_filename(fname, sizeof(fname), file_prefix, ts_ns, ".txt");
    int fd = openat(dir_fd, fname, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (using_static) __atomic_store_n(&g_emit_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    e.fd = fd;
    if (using_static) g_emit_fd = fd;

    long tid = get_tid_safe();
    uintptr_t stack_lo = 0u, stack_hi = 0u;
    const char *tname = "unknown";
    (void)lookup_thread_info(tid, &stack_lo, &stack_hi, &tname);

    const uint8_t *base_ptr = __atomic_load_n(&g_mem_base, __ATOMIC_RELAXED);
    uintptr_t ubase = untag_ptr(base_ptr);
    uintptr_t usi = info ? untag_ptr(info->si_addr) : 0u;
    int si_in_guest = (ubase != 0u && usi >= ubase && usi < ubase + DW8_GUEST_HEAP_END) ? 1 : 0;

    int x28_is_guest_base = 0;
    uintptr_t pc = 0u;
    uintptr_t fp = 0u;

    const ucontext_t *uc = (const ucontext_t *)uctx;
#if defined(__aarch64__)
    uint64_t x28_val = uc ? (uint64_t)uc->uc_mcontext.regs[28] : 0ull;
    if (ubase != 0u && untag_ptr((const void *)(uintptr_t)x28_val) == ubase) {
        x28_is_guest_base = 1;
    }
    if (uc) {
        pc = (uintptr_t)uc->uc_mcontext.pc;
        fp = (uintptr_t)uc->uc_mcontext.regs[29];
    }
#elif defined(__x86_64__)
    if (uc) {
        pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    }
#endif

    const char *tel_src = __atomic_load_n(&g_tel_src_str, __ATOMIC_RELAXED);
    if (!tel_src) tel_src = "UNKNOWN";

    emit_str(&e, "dw8_dump_kind="); emit_str(&e, kind); emit_ch(&e, '\n');
    emit_str(&e, "build_id="); emit_str(&e, g_build_id[0] ? g_build_id : "unknown"); emit_ch(&e, '\n');
    emit_str(&e, "ts_mono_ns="); emit_dec_u64(&e, ts_ns); emit_ch(&e, '\n');
    emit_str(&e, "sig="); emit_dec_i64(&e, sig);
    emit_str(&e, " si_code="); emit_dec_i64(&e, info ? info->si_code : 0);
    emit_str(&e, " si_addr="); emit_hex64(&e, info ? (uint64_t)(uintptr_t)info->si_addr : 0ull);
    emit_str(&e, " si_in_guest="); emit_dec_i64(&e, si_in_guest); emit_ch(&e, '\n');
    emit_str(&e, "tid="); emit_dec_i64(&e, tid);
    emit_str(&e, " thread_name="); emit_str(&e, tname); emit_ch(&e, '\n');
    emit_str(&e, "x28_is_guest_base="); emit_dec_i64(&e, x28_is_guest_base); emit_ch(&e, '\n');
    emit_str(&e, "guest_mem_base="); emit_hex64(&e, (uint64_t)(uintptr_t)base_ptr); emit_ch(&e, '\n');
    emit_str(&e, "telemetry_source="); emit_str(&e, tel_src); emit_ch(&e, '\n');

    /* Host registers */
#if defined(__aarch64__)
    if (uc) {
        emit_str(&e, "regs_arm64:\n");
        for (int i = 0; i < 31; ++i) {
            if ((i % 4) == 0) emit_str(&e, " ");
            emit_str(&e, " x"); emit_dec_u64( &e, (uint64_t)i); emit_ch(&e, '=');
            emit_hex64(&e, (uint64_t)uc->uc_mcontext.regs[i]);
            if ((i % 4) == 3 || i == 30) emit_ch(&e, '\n');
        }
        emit_str(&e, "  sp="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.sp);
        emit_str(&e, " pc="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.pc);
        emit_str(&e, " pstate="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.pstate);
        emit_ch(&e, '\n');
    }
#elif defined(__x86_64__)
    if (uc) {
        emit_str(&e, "regs_x86_64:\n");
        emit_str(&e, "  rip="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RIP]);
        emit_str(&e, " rsp="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RSP]);
        emit_str(&e, " rbp="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RBP]);
        emit_ch(&e, '\n');
        emit_str(&e, "  rax="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RAX]);
        emit_str(&e, " rbx="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RBX]);
        emit_str(&e, " rcx="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RCX]);
        emit_str(&e, " rdx="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RDX]);
        emit_ch(&e, '\n');
        emit_str(&e, "  rsi="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RSI]);
        emit_str(&e, " rdi="); emit_hex64(&e, (uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
        emit_ch(&e, '\n');
    }
#endif

    emit_fp_backtrace(&e, pc, fp, stack_lo, stack_hi);
    emit_cpu_snapshot(&e);
    emit_game_and_breadcrumbs(&e);

    emit_flush(&e);
    (void)fsync(fd);
    close(fd);

    if (using_static) {
        g_emit_fd = -1;
        __atomic_store_n(&g_emit_busy, 0, __ATOMIC_RELEASE);
    }
}

static void dw8_fatal_sig_handler(int sig, siginfo_t *info, void *uctx);

#if defined(__clang__) || defined(__GNUC__)
#define DW8_NO_ASAN __attribute__((no_sanitize("address")))
#else
#define DW8_NO_ASAN
#endif

static uint32_t crash_rd_u32_unaligned(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

static int crash_safeseh_allows_va(uint32_t handler_va) {
    if (handler_va < DW8_GUEST_TEXT_LO || handler_va >= DW8_GUEST_TEXT_HI) {
        return 0;
    }
    uint32_t seq1 = __atomic_load_n(&g_crash_safeseh_seq, __ATOMIC_ACQUIRE);
    if ((seq1 & 1u) != 0u) {
        return 0; /* Writer mid-update: fail closed */
    }
    int enabled = __atomic_load_n(&g_crash_safeseh_enabled, __ATOMIC_RELAXED);
    uint32_t cnt = __atomic_load_n(&g_crash_safeseh_count, __ATOMIC_RELAXED);
    if (cnt > DW8_CRASH_SAFESEH_CAP) cnt = DW8_CRASH_SAFESEH_CAP;

    int ok = 0;
    if (!enabled || cnt == 0u) {
        ok = 1;
    } else {
        uint32_t lo = 0u, hi = cnt;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            uint32_t v = g_crash_safeseh_vas[mid];
            if (v == handler_va) {
                ok = 1;
                break;
            }
            if (v < handler_va) lo = mid + 1u;
            else                hi = mid;
        }
    }
    uint32_t seq2 = __atomic_load_n(&g_crash_safeseh_seq, __ATOMIC_ACQUIRE);
    if (seq1 != seq2) {
        return 0;
    }
    return ok;
}

static int crash_validate_guest_seh_chain(const uint8_t *base_ptr, uint32_t fs_base) {
    uint32_t cur       = crash_rd_u32_unaligned(base_ptr + fs_base + 0x00u);
    uint32_t stack_top = crash_rd_u32_unaligned(base_ptr + fs_base + 0x04u);
    uint32_t stack_bot = crash_rd_u32_unaligned(base_ptr + fs_base + 0x08u);
    int has_tib_bounds = (stack_top > stack_bot &&
                          stack_bot >= DW8_GUEST_TIB_LO &&
                          stack_top <= (uint32_t)DW8_GUEST_HEAP_END);

    if (cur == 0xFFFFFFFFu) {
        return 1; /* Host-only protected dw8_seh_frame_t with empty FS:[0] chain */
    }

    int depth = 0;
    while (cur != 0xFFFFFFFFu) {
        if (depth >= DW8_CRASH_SEH_MAX_HOP) return 0;
        if ((cur & 3u) != 0u || cur < DW8_GUEST_TIB_LO) return 0;
        int in_tib = (has_tib_bounds && cur >= stack_bot && cur + 8u <= stack_top);
        int in_def = (cur >= DW8_GUEST_STACK_LO && cur + 8u <= DW8_GUEST_STACK_HI);
        if (!in_tib && !in_def) return 0;

        uint32_t next       = crash_rd_u32_unaligned(base_ptr + cur + 0u);
        uint32_t handler_va = crash_rd_u32_unaligned(base_ptr + cur + 4u);
        if (!crash_safeseh_allows_va(handler_va)) {
            return 0; /* Non-SafeSEH or out-of-.text handler: reject immediately */
        }
        if (next != 0xFFFFFFFFu && next <= cur) {
            return 0; /* Corrupt non-ascending SEH chain */
        }
        cur = next;
        depth++;
    }
    return (depth > 0) ? 1 : 0;
}

static uint32_t decode_fault_access_type(const ucontext_t *uc) {
#if defined(__x86_64__)
    if (uc) {
        uint64_t err = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
        if (err & 0x10ULL) return 8u; /* PF_INSTR */
        if (err & 0x02ULL) return 1u; /* PF_WRITE */
    }
    return 0u;
#elif defined(__aarch64__)
    if (uc) {
        /* Scan __reserved[] for esr_context (ESR_MAGIC = 0x45535201, size >= 16) */
        const uint8_t *p = (const uint8_t *)uc->uc_mcontext.__reserved;
        size_t off = 0u;
        while (off + 16u <= sizeof(uc->uc_mcontext.__reserved)) {
            uint32_t magic = crash_rd_u32_unaligned(p + off);
            uint32_t sz    = crash_rd_u32_unaligned(p + off + 4u);
            if (magic == 0u || sz < 8u || (sz & 7u) != 0u ||
                off + sz > sizeof(uc->uc_mcontext.__reserved)) {
                break;
            }
            if (magic == 0x45535201u && sz >= 16u) {
                uint64_t esr = 0ull;
                memcpy(&esr, p + off + 8u, sizeof(esr));
                uint32_t ec = (uint32_t)((esr >> 26) & 0x3Fu);
                if (ec == 0x20u || ec == 0x21u) return 8u; /* Instruction abort */
                if (esr & (1ULL << 6)) return 1u;          /* WnR == 1 (write) */
                return 0u;
            }
            off += sz;
        }
    }
    return 0u;
#else
    (void)uc;
    return 0u;
#endif
}

DW8_NO_ASAN static int try_seh_trampoline_redirect(int sig, const siginfo_t *info, void *uctx) {
    /* (a) Kill-switch & eligible hardware signal check */
    if (!__atomic_load_n(&g_seh_trampoline_enabled, __ATOMIC_ACQUIRE)) return 0;
    if (sig != SIGSEGV && sig != SIGBUS && sig != SIGFPE) return 0;
    uintptr_t stub_pc = __atomic_load_n(&g_seh_recovery_stub_pc, __ATOMIC_ACQUIRE);
    if (stub_pc == 0u || uctx == NULL) return 0;

    /* (b) Active protected dw8_seh_frame_t MUST exist on this thread (RT-C02) */
    if (__atomic_load_n(&g_tls_crash_seh_top, __ATOMIC_ACQUIRE) == NULL) return 0;

    /* (c) Four-fold safety predicate & re-entrancy guard */
    if (__atomic_load_n(&g_tls_seh_tramp_active, __ATOMIC_ACQUIRE) != 0) return 0;
    const dw8_cpu_view_t *c =
        (const dw8_cpu_view_t *)__atomic_load_n(&g_tls_active_cpu, __ATOMIC_RELAXED);
    if (!c) return 0;
    if ((c->fs_base & 3u) != 0u ||
        c->fs_base < DW8_GUEST_TIB_LO ||
        c->fs_base > (DW8_GUEST_TIB_HI - 16u)) {
        return 0;
    }

    const uint8_t *base_ptr = __atomic_load_n(&g_mem_base, __ATOMIC_RELAXED);
    uintptr_t ubase = untag_ptr(base_ptr);
    if (ubase == 0u) return 0;

    uintptr_t usi = info ? untag_ptr(info->si_addr) : 0u;
    uint32_t fault_guest_va = 0u;
    if (sig == SIGSEGV || sig == SIGBUS) {
        if (!info || usi < ubase || (usi - ubase) >= DW8_GUEST_WINDOW_END) {
            return 0; /* Fault address outside 4 GiB guest window: stay in crash handler */
        }
        fault_guest_va = (uint32_t)(usi - ubase);
    }

    ucontext_t *uc = (ucontext_t *)uctx;
    uint64_t orig_pc = 0ull;
    uint64_t orig_sp = 0ull;
#if defined(__aarch64__)
    uint64_t x28_val = (uint64_t)uc->uc_mcontext.regs[28];
    if (untag_ptr((const void *)(uintptr_t)x28_val) != ubase) {
        return 0; /* Fault occurred outside -ffixed-x28 guest/runtime context */
    }
    orig_pc = (uint64_t)uc->uc_mcontext.pc;
    orig_sp = (uint64_t)uc->uc_mcontext.sp;
    uintptr_t new_sp = untag_ptr((const void *)(uintptr_t)orig_sp) & ~15ULL;
    if (g_tls_stack_lo != 0u && g_tls_stack_hi > g_tls_stack_lo) {
        if (new_sp < g_tls_stack_lo + 1024u || new_sp > g_tls_stack_hi) return 0;
    }
#elif defined(__x86_64__)
    orig_pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    orig_sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    if (orig_sp < 256ull) return 0;
    uintptr_t aligned_sp = ((uintptr_t)orig_sp - 128u) & ~(uintptr_t)15u;
    uintptr_t new_sp = aligned_sp - 8u; /* System V AMD64 post-CALL: RSP % 16 == 8 */
    if (g_tls_stack_lo != 0u && g_tls_stack_hi > g_tls_stack_lo) {
        if (new_sp < g_tls_stack_lo + 1024u || new_sp + 16u > g_tls_stack_hi) return 0;
    }
#else
    return 0;
#endif

    /* (d) Lock-free SafeSEH pre-check on guest FS:[0] chain */
    if (!crash_validate_guest_seh_chain((const uint8_t *)ubase, c->fs_base)) {
        return 0;
    }

    /* All predicates passed: record TLS handoff, arm re-entrancy guard, redirect ucontext */
    g_tls_seh_handoff.sig            = sig;
    g_tls_seh_handoff.si_code        = info ? info->si_code : 0;
    g_tls_seh_handoff.fault_guest_va = fault_guest_va;
    g_tls_seh_handoff.access_type    = (sig == SIGSEGV || sig == SIGBUS) ? decode_fault_access_type(uc) : 0u;
    g_tls_seh_handoff.orig_host_pc   = orig_pc;
    g_tls_seh_handoff.orig_host_sp   = orig_sp;
    __atomic_store_n(&g_tls_seh_tramp_active, 1, __ATOMIC_RELEASE);

#if defined(__aarch64__)
    uc->uc_mcontext.sp       = (uint64_t)new_sp;
    uc->uc_mcontext.regs[30] = 0ULL;
    uc->uc_mcontext.pc       = (uint64_t)stub_pc;
#elif defined(__x86_64__)
    *(uint64_t *)new_sp = 0ULL;
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)new_sp;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)stub_pc;
#endif
    return 1;
}

static void dw8_chain_or_reraise_fatal(int sig, siginfo_t *info, void *uctx) {
    const struct sigaction *old = (sig > 0 && sig < NSIG) ? &g_old_act[sig] : NULL;
    if (old && (old->sa_flags & SA_SIGINFO) &&
        old->sa_sigaction != NULL && old->sa_sigaction != dw8_fatal_sig_handler) {
        old->sa_sigaction(sig, info, uctx);
        return;
    }
    if (old && !(old->sa_flags & SA_SIGINFO) &&
        old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN &&
        old->sa_handler != (void (*)(int))dw8_fatal_sig_handler) {
        old->sa_handler(sig);
        return;
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigaction(sig, &dfl, NULL);
    long tid = get_tid_safe();
    (void)syscall(SYS_tgkill, getpid(), tid, sig);
}

static void dw8_fatal_sig_handler(int sig, siginfo_t *info, void *uctx) {
    int saved_errno = errno;
    if (g_tls_in_fatal) {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigaction(sig, &dfl, NULL);
        (void)syscall(SYS_tgkill, getpid(), get_tid_safe(), sig);
        errno = saved_errno;
        return;
    }
    if (try_seh_trampoline_redirect(sig, info, uctx)) {
        errno = saved_errno;
        return;
    }
    g_tls_in_fatal = 1;
    write_dump_common("crash", "crash_", sig, info, uctx);
    errno = saved_errno;
    dw8_chain_or_reraise_fatal(sig, info, uctx);
}

static void dw8_watchdog_sig_handler(int sig, siginfo_t *info, void *uctx) {
    int saved_errno = errno;
    if (g_tls_in_hang) {
        errno = saved_errno;
        return;
    }
    g_tls_in_hang = 1;
    write_dump_common("hang", "hang_", sig, info, uctx);
    g_tls_in_hang = 0;
    errno = saved_errno;
}

/* ---------- Watchdog API ---------- */

int dw8_watchdog_signum(void) {
    int sig = SIGRTMIN + 2;
    if (sig > SIGRTMAX) return -1;
    return sig;
}

void dw8_watchdog_heartbeat(int thread_slot) {
    if (thread_slot < 0 || thread_slot >= DW8_WD_SLOT_COUNT) return;
    __atomic_store_n(&g_wd_hb_ns[thread_slot], crash_mono_ns(), __ATOMIC_RELEASE);
    __atomic_store_n(&g_wd_slot_tid[thread_slot], get_tid_safe(), __ATOMIC_RELEASE);
}

static int exempt_bit_to_idx(uint32_t bit) {
    for (int i = 0; i < DW8_WD_EXEMPT_BIT_COUNT; ++i) {
        if (bit == (1u << i)) return i;
    }
    return -1;
}

static void init_default_exempt_caps(void) {
    for (int i = 0; i < DW8_WD_EXEMPT_BIT_COUNT; ++i) {
        __atomic_store_n(&g_wd_exempt_cap_ns[i], 0ull, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_wd_exempt_cap_ns[3], DW8_WD_CAP_PSO_PREWARM_NS, __ATOMIC_RELAXED);
    __atomic_store_n(&g_wd_exempt_cap_ns[5], DW8_WD_CAP_SAVE_IO_NS, __ATOMIC_RELAXED);
    __atomic_store_n(&g_wd_exempt_cap_ns[6], DW8_WD_CAP_DRS_RESIZE_NS, __ATOMIC_RELAXED);
    __atomic_store_n(&g_wd_exempt_cap_ns[7], DW8_WD_CAP_MEM_RECLAIM_NS, __ATOMIC_RELAXED);
    __atomic_store_n(&g_wd_exempt_cap_ns[8], DW8_WD_CAP_BUG_BUNDLE_NS, __ATOMIC_RELAXED);
}

void dw8_watchdog_set_exempt_cap_ms_for_test(uint32_t exempt_bit, uint64_t cap_ms) {
    int idx = exempt_bit_to_idx(exempt_bit);
    if (idx < 0) return;
    if (cap_ms == 0ull) {
        if (idx == 3) __atomic_store_n(&g_wd_exempt_cap_ns[idx], DW8_WD_CAP_PSO_PREWARM_NS, __ATOMIC_RELEASE);
        else if (idx == 5) __atomic_store_n(&g_wd_exempt_cap_ns[idx], DW8_WD_CAP_SAVE_IO_NS, __ATOMIC_RELEASE);
        else if (idx == 6) __atomic_store_n(&g_wd_exempt_cap_ns[idx], DW8_WD_CAP_DRS_RESIZE_NS, __ATOMIC_RELEASE);
        else if (idx == 7) __atomic_store_n(&g_wd_exempt_cap_ns[idx], DW8_WD_CAP_MEM_RECLAIM_NS, __ATOMIC_RELEASE);
        else if (idx == 8) __atomic_store_n(&g_wd_exempt_cap_ns[idx], DW8_WD_CAP_BUG_BUNDLE_NS, __ATOMIC_RELEASE);
        else __atomic_store_n(&g_wd_exempt_cap_ns[idx], 0ull, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_wd_exempt_cap_ns[idx], cap_ms * 1000000ull, __ATOMIC_RELEASE);
    }
}

void dw8_watchdog_set_exempt(uint32_t mask, int enable) {
    uint64_t now = crash_mono_ns();
    if (enable) {
        for (int i = 0; i < DW8_WD_EXEMPT_BIT_COUNT; ++i) {
            uint32_t bit = (1u << i);
            if (mask & bit) {
                uint32_t cur = __atomic_load_n(&g_wd_exempt_mask, __ATOMIC_RELAXED);
                if (!(cur & bit)) {
                    __atomic_store_n(&g_wd_exempt_enter_ns[i], now, __ATOMIC_RELEASE);
                }
            }
        }
        __atomic_fetch_or(&g_wd_exempt_mask, mask & DW8_WD_EXEMPT_ALL_MASK, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_and(&g_wd_exempt_mask, ~(mask & DW8_WD_EXEMPT_ALL_MASK), __ATOMIC_RELEASE);
        for (int i = 0; i < DW8_WD_EXEMPT_BIT_COUNT; ++i) {
            if (mask & (1u << i)) {
                __atomic_store_n(&g_wd_exempt_enter_ns[i], 0ull, __ATOMIC_RELEASE);
            }
        }
    }
}

uint32_t dw8_watchdog_get_effective_exempt(void) {
    uint32_t raw = __atomic_load_n(&g_wd_exempt_mask, __ATOMIC_ACQUIRE) & DW8_WD_EXEMPT_ALL_MASK;
    if (raw == 0u) return 0u;
    uint64_t now = crash_mono_ns();
    uint32_t eff = 0u;
    for (int i = 0; i < DW8_WD_EXEMPT_BIT_COUNT; ++i) {
        uint32_t bit = (1u << i);
        if (!(raw & bit)) continue;
        uint64_t cap = __atomic_load_n(&g_wd_exempt_cap_ns[i], __ATOMIC_ACQUIRE);
        if (cap > 0ull) {
            uint64_t enter = __atomic_load_n(&g_wd_exempt_enter_ns[i], __ATOMIC_ACQUIRE);
            if (enter > 0ull && now > enter && (now - enter) >= cap) {
                /* Expired: treat as ineffective so real deadlocks are never masked */
                continue;
            }
        }
        eff |= bit;
    }
    return eff;
}

static void *watchdog_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "DW8_Watchdog");
#endif
    int wd_sig = dw8_watchdog_signum();
    while (!__atomic_load_n(&g_wd_stop, __ATOMIC_ACQUIRE)) {
        uint32_t poll_ms = __atomic_load_n(&g_wd_poll_ms, __ATOMIC_ACQUIRE);
        if (poll_ms < 20u) poll_ms = 20u;
        struct timespec ts = { (time_t)(poll_ms / 1000u), (long)((poll_ms % 1000u) * 1000000u) };
        nanosleep(&ts, NULL);
        if (__atomic_load_n(&g_wd_stop, __ATOMIC_ACQUIRE)) break;

        if (dw8_watchdog_get_effective_exempt() != 0u) continue;

        uint64_t now = crash_mono_ns();
        uint64_t stall_ns = (uint64_t)__atomic_load_n(&g_wd_stall_ms, __ATOMIC_ACQUIRE) * 1000000ull;
        if (wd_sig < 0) continue;

        for (int s = 0; s < DW8_WD_SLOT_COUNT; ++s) {
            uint64_t hb = __atomic_load_n(&g_wd_hb_ns[s], __ATOMIC_ACQUIRE);
            long tid = __atomic_load_n(&g_wd_slot_tid[s], __ATOMIC_ACQUIRE);
            if (hb == 0ull || tid <= 0) continue;
            if (now > hb && (now - hb) > stall_ns) {
                (void)syscall(SYS_tgkill, getpid(), tid, wd_sig);
                /* Bump heartbeat timestamp by stall_ns to avoid flooding every poll tick */
                __atomic_store_n(&g_wd_hb_ns[s], now, __ATOMIC_RELEASE);
            }
        }
    }
    return NULL;
}

int dw8_watchdog_start(uint32_t poll_ms, uint32_t stall_ms) {
    const char *dis = getenv("DW8_WATCHDOG_DISABLE");
    if (dis && dis[0] == '1') {
        __atomic_store_n(&g_wd_disabled, 1, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&g_wd_disabled, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_init_mtx);
    if (g_wd_running) {
        pthread_mutex_unlock(&g_init_mtx);
        return 0;
    }
    __atomic_store_n(&g_wd_poll_ms, (poll_ms > 0u) ? poll_ms : DW8_WD_DEFAULT_POLL_MS, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wd_stall_ms, (stall_ms > 0u) ? stall_ms : DW8_WD_DEFAULT_STALL_MS, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wd_stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&g_wd_thread, NULL, watchdog_main, NULL) != 0) {
        pthread_mutex_unlock(&g_init_mtx);
        return -1;
    }
    g_wd_running = 1;
    pthread_mutex_unlock(&g_init_mtx);
    return 0;
}

void dw8_watchdog_stop(void) {
    pthread_mutex_lock(&g_init_mtx);
    if (!g_wd_running) {
        pthread_mutex_unlock(&g_init_mtx);
        return;
    }
    __atomic_store_n(&g_wd_stop, 1, __ATOMIC_RELEASE);
    pthread_t th = g_wd_thread;
    g_wd_running = 0;
    pthread_mutex_unlock(&g_init_mtx);
    pthread_join(th, NULL);
}

/* ---------- Init / Shutdown / Thread Registration ---------- */

static int mkdir_p_local(const char *path) {
    if (!path || !path[0]) return -1;
    char tmp[512];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1u);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

int dw8_crash_handler_init(const char *diag_dir, const char *build_id_hex) {
    init_default_exempt_caps();
    dw8_crash_reload_seh_trampoline_env();

    const char *dis = getenv("DW8_CRASH_HANDLER_DISABLE");
    if (dis && dis[0] == '1') {
        __atomic_store_n(&g_crash_disabled, 1, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&g_crash_disabled, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_init_mtx);
    if (__atomic_load_n(&g_crash_inited, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_init_mtx);
        return 0;
    }
    if (!diag_dir || !diag_dir[0]) {
        pthread_mutex_unlock(&g_init_mtx);
        return -1;
    }
    if (mkdir_p_local(diag_dir) != 0) {
        pthread_mutex_unlock(&g_init_mtx);
        return -1;
    }
    size_t dlen = strlen(diag_dir);
    if (dlen >= sizeof(g_diag_dir)) {
        pthread_mutex_unlock(&g_init_mtx);
        return -1;
    }
    memcpy(g_diag_dir, diag_dir, dlen + 1u);

    if (build_id_hex && build_id_hex[0]) {
        size_t blen = strlen(build_id_hex);
        if (blen >= sizeof(g_build_id)) blen = sizeof(g_build_id) - 1u;
        memcpy(g_build_id, build_id_hex, blen);
        g_build_id[blen] = '\0';
    } else {
        strcpy(g_build_id, "unknown");
    }

    int dfd = open(g_diag_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        pthread_mutex_unlock(&g_init_mtx);
        return -1;
    }
    g_diag_dir_fd = dfd;

    static const int k_fatal_sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP };
    g_installed_sig_count = 0;
    for (size_t i = 0u; i < sizeof(k_fatal_sigs) / sizeof(k_fatal_sigs[0]); ++i) {
        int s = k_fatal_sigs[i];
        struct sigaction act;
        memset(&act, 0, sizeof(act));
        act.sa_sigaction = dw8_fatal_sig_handler;
        act.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&act.sa_mask);
        if (sigaction(s, &act, &g_old_act[s]) == 0) {
            g_installed_sigs[g_installed_sig_count++] = s;
        }
    }

    int wd_sig = dw8_watchdog_signum();
    if (wd_sig > 0 && wd_sig < NSIG) {
        struct sigaction act;
        memset(&act, 0, sizeof(act));
        act.sa_sigaction = dw8_watchdog_sig_handler;
        act.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&act.sa_mask);
        if (sigaction(wd_sig, &act, &g_old_act[wd_sig]) == 0) {
            g_installed_wd_sig = wd_sig;
        }
    }

    __atomic_store_n(&g_crash_inited, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_init_mtx);
    return 0;
}

void dw8_crash_handler_shutdown(void) {
    dw8_watchdog_stop();
    pthread_mutex_lock(&g_init_mtx);
    if (__atomic_load_n(&g_crash_inited, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < g_installed_sig_count; ++i) {
            int s = g_installed_sigs[i];
            sigaction(s, &g_old_act[s], NULL);
        }
        g_installed_sig_count = 0;
        if (g_installed_wd_sig > 0 && g_installed_wd_sig < NSIG) {
            sigaction(g_installed_wd_sig, &g_old_act[g_installed_wd_sig], NULL);
            g_installed_wd_sig = -1;
        }
        if (g_diag_dir_fd >= 0) {
            close(g_diag_dir_fd);
            g_diag_dir_fd = -1;
        }
        __atomic_store_n(&g_crash_inited, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_init_mtx);
}

static void altstack_tls_dtor(void *mem) {
    if (!mem) return;
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_flags = SS_DISABLE;
    (void)sigaltstack(&ss, NULL);
    (void)munmap(mem, DW8_SIGALTSTACK_BYTES);
    g_tls_altstack_mem = NULL;
}

static void altstack_key_init_once(void) {
    if (pthread_key_create(&g_altstack_key, altstack_tls_dtor) == 0) {
        g_altstack_key_ok = 1;
    }
}

void dw8_crash_register_own_thread(const char *thread_name) {
    if (__atomic_load_n(&g_crash_disabled, __ATOMIC_ACQUIRE)) return;

    if (thread_name && thread_name[0]) {
        size_t len = strlen(thread_name);
        if (len >= sizeof(g_tls_thread_name)) len = sizeof(g_tls_thread_name) - 1u;
        memcpy(g_tls_thread_name, thread_name, len);
        g_tls_thread_name[len] = '\0';
    }

    /* Pre-capture [stack_lo, stack_hi] outside signal context */
    uintptr_t lo = 0u, hi = 0u;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *saddr = NULL;
        size_t ssize = 0u;
        if (pthread_attr_getstack(&attr, &saddr, &ssize) == 0 && saddr && ssize > 0u) {
            lo = untag_ptr(saddr);
            hi = lo + ssize;
        }
        pthread_attr_destroy(&attr);
    }
    g_tls_stack_lo = lo;
    g_tls_stack_hi = hi;

    /* Install 64 KiB sigaltstack on OWN threads only (idempotent per thread) */
    if (g_tls_altstack_mem == NULL) {
        (void)pthread_once(&g_altstack_key_once, altstack_key_init_once);
        void *alt_mem = mmap(NULL, DW8_SIGALTSTACK_BYTES, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (alt_mem != MAP_FAILED) {
            stack_t ss;
            memset(&ss, 0, sizeof(ss));
            ss.ss_sp = alt_mem;
            ss.ss_size = DW8_SIGALTSTACK_BYTES;
            ss.ss_flags = 0;
            if (sigaltstack(&ss, NULL) != 0) {
                munmap(alt_mem, DW8_SIGALTSTACK_BYTES);
            } else {
                g_tls_altstack_mem = alt_mem;
                if (g_altstack_key_ok) {
                    (void)pthread_setspecific(g_altstack_key, alt_mem);
                }
            }
        }
    }

    long tid = get_tid_safe();
    int slot = g_tls_tracked_slot;
    if (slot < 0 || slot >= DW8_MAX_TRACKED_THRDS) {
        uint32_t idx = __atomic_fetch_add(&g_tracked_count, 1u, __ATOMIC_ACQ_REL);
        if (idx < DW8_MAX_TRACKED_THRDS) {
            slot = (int)idx;
            g_tls_tracked_slot = slot;
        }
    }
    if (slot >= 0 && slot < DW8_MAX_TRACKED_THRDS) {
        g_tracked[slot].stack_lo = lo;
        g_tracked[slot].stack_hi = hi;
        memcpy(g_tracked[slot].name, g_tls_thread_name, sizeof(g_tracked[slot].name));
        void *cur_cpu = __atomic_load_n(&g_tls_active_cpu, __ATOMIC_RELAXED);
        __atomic_store_n(&g_tracked[slot].active_cpu, cur_cpu, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tracked[slot].tid, tid, __ATOMIC_RELEASE);
    }
}

/* ---------- Context & Breadcrumb API ---------- */

void dw8_crash_set_guest_mem_base(void *mem_base) {
    __atomic_store_n(&g_mem_base, (uint8_t *)mem_base, __ATOMIC_RELEASE);
}

void *dw8_crash_get_guest_mem_base(void) {
    return (void *)__atomic_load_n(&g_mem_base, __ATOMIC_ACQUIRE);
}

void dw8_crash_set_telemetry_source_str(const char *src_name) {
    __atomic_store_n(&g_tel_src_str, src_name ? src_name : "UNKNOWN", __ATOMIC_RELEASE);
}

void dw8_crash_set_active_cpu(void *cpu_ptr) {
    __atomic_store_n(&g_tls_active_cpu, cpu_ptr, __ATOMIC_RELAXED);
    int slot = g_tls_tracked_slot;
    if (slot >= 0 && slot < DW8_MAX_TRACKED_THRDS) {
        __atomic_store_n(&g_tracked[slot].active_cpu, cpu_ptr, __ATOMIC_RELEASE);
    }
}

void *dw8_crash_get_active_cpu(void) {
    return __atomic_load_n(&g_tls_active_cpu, __ATOMIC_RELAXED);
}

void dw8_crash_get_game_snapshot(uint32_t *out_frame, uint32_t *out_world_va, uint32_t *out_col_va) {
    if (out_frame) *out_frame = __atomic_load_n(&g_snap_frame, __ATOMIC_ACQUIRE);
    if (out_world_va) *out_world_va = __atomic_load_n(&g_snap_world_va, __ATOMIC_ACQUIRE);
    if (out_col_va) *out_col_va = __atomic_load_n(&g_snap_col_va, __ATOMIC_ACQUIRE);
}

uint32_t dw8_crash_snapshot_threads(dw8_thread_cpu_snap_t *out_snaps, uint32_t max_snaps) {
    if (!out_snaps || max_snaps == 0u) return 0u;
    uint32_t total = __atomic_load_n(&g_tracked_count, __ATOMIC_ACQUIRE);
    if (total > DW8_MAX_TRACKED_THRDS) total = DW8_MAX_TRACKED_THRDS;
    uint32_t written = 0u;
    long caller_tid = get_tid_safe();
    int caller_seen = 0;

    for (uint32_t i = 0u; i < total && written < max_snaps; ++i) {
        long tid = __atomic_load_n(&g_tracked[i].tid, __ATOMIC_ACQUIRE);
        if (tid <= 0) continue;
        if (tid == caller_tid) caller_seen = 1;

        dw8_thread_cpu_snap_t *dst = &out_snaps[written++];
        memset(dst, 0, sizeof(*dst));
        dst->tid = tid;
        memcpy(dst->name, g_tracked[i].name, sizeof(dst->name) - 1u);
        dst->name[sizeof(dst->name) - 1u] = '\0';

        const dw8_cpu_view_t *cpu =
            (const dw8_cpu_view_t *)__atomic_load_n(&g_tracked[i].active_cpu, __ATOMIC_ACQUIRE);
        if (cpu != NULL) {
            dst->has_active_cpu = 1u;
            dst->guest_eip = __atomic_load_n(&cpu->eip, __ATOMIC_RELAXED);
            dst->guest_esp = __atomic_load_n(&cpu->esp, __ATOMIC_RELAXED);
        }
    }

    if (!caller_seen && written < max_snaps) {
        const dw8_cpu_view_t *cpu =
            (const dw8_cpu_view_t *)__atomic_load_n(&g_tls_active_cpu, __ATOMIC_RELAXED);
        if (cpu != NULL) {
            dw8_thread_cpu_snap_t *dst = &out_snaps[written++];
            memset(dst, 0, sizeof(*dst));
            dst->tid = caller_tid;
            memcpy(dst->name, g_tls_thread_name, sizeof(dst->name) - 1u);
            dst->name[sizeof(dst->name) - 1u] = '\0';
            dst->has_active_cpu = 1u;
            dst->guest_eip = __atomic_load_n(&cpu->eip, __ATOMIC_RELAXED);
            dst->guest_esp = __atomic_load_n(&cpu->esp, __ATOMIC_RELAXED);
        }
    }

    return written;
}

void dw8_crash_reload_seh_trampoline_env(void) {
    const char *e = getenv("DW8_SEH_TRAMPOLINE");
    int en = 1;
    if (e && (e[0] == '0' || e[0] == 'f' || e[0] == 'F')) {
        en = 0;
    }
    __atomic_store_n(&g_seh_trampoline_enabled, en, __ATOMIC_RELEASE);
}

void dw8_crash_register_seh_recovery_stub(uintptr_t stub_pc) {
    __atomic_store_n(&g_seh_recovery_stub_pc, stub_pc, __ATOMIC_RELEASE);
}

void dw8_crash_publish_safeseh_snapshot(const uint32_t *sorted_vas, uint32_t count, int enabled) {
    __atomic_fetch_add(&g_crash_safeseh_seq, 1u, __ATOMIC_ACQ_REL); /* odd: writer active */
    uint32_t n = (sorted_vas && count > 0u)
                     ? ((count > DW8_CRASH_SAFESEH_CAP) ? DW8_CRASH_SAFESEH_CAP : count)
                     : 0u;
    if (n > 0u) {
        memcpy(g_crash_safeseh_vas, sorted_vas, (size_t)n * sizeof(uint32_t));
    }
    __atomic_store_n(&g_crash_safeseh_count, n, __ATOMIC_RELAXED);
    __atomic_store_n(&g_crash_safeseh_enabled, enabled ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_crash_safeseh_seq, 1u, __ATOMIC_RELEASE); /* even: snapshot ready */
}

void dw8_crash_set_seh_frame_top(void *frame_top) {
    if (frame_top != NULL) {
        dw8_crash_reload_seh_trampoline_env();
    }
    __atomic_store_n(&g_tls_crash_seh_top, frame_top, __ATOMIC_RELEASE);
}

void *dw8_crash_get_seh_frame_top(void) {
    return __atomic_load_n(&g_tls_crash_seh_top, __ATOMIC_ACQUIRE);
}

int dw8_crash_is_seh_tramp_active(void) {
    return __atomic_load_n(&g_tls_seh_tramp_active, __ATOMIC_ACQUIRE);
}

int dw8_crash_consume_seh_handoff(dw8_seh_sig_handoff_t *out) {
    if (__atomic_load_n(&g_tls_seh_tramp_active, __ATOMIC_ACQUIRE) == 0) {
        return 0;
    }
    if (out) {
        *out = g_tls_seh_handoff;
    }
    return 1;
}

void dw8_crash_clear_seh_tramp_active(void) {
    __atomic_store_n(&g_tls_seh_tramp_active, 0, __ATOMIC_RELEASE);
}

void dw8_crash_update_game_snapshot(uint32_t frame, uint32_t world_va, uint32_t col_va) {
    __atomic_store_n(&g_snap_frame, frame, __ATOMIC_RELAXED);
    __atomic_store_n(&g_snap_world_va, world_va, __ATOMIC_RELAXED);
    __atomic_store_n(&g_snap_col_va, col_va, __ATOMIC_RELAXED);
}

void dw8_crash_record_vfs_open(uint32_t linkdata_id) {
    uint32_t idx = __atomic_fetch_add(&g_vfs_head, 1u, __ATOMIC_RELAXED) % DW8_VFS_RING_CAP;
    __atomic_store_n(&g_vfs_ring[idx], linkdata_id, __ATOMIC_RELAXED);
}

void dw8_crash_record_gfx_op(uint32_t op_tag, uint32_t arg0, uint32_t arg1) {
    uint32_t idx = __atomic_fetch_add(&g_gfx_head, 1u, __ATOMIC_RELAXED) % DW8_GFX_RING_CAP;
    g_gfx_ring[idx].op_tag = op_tag;
    g_gfx_ring[idx].arg0 = arg0;
    g_gfx_ring[idx].arg1 = arg1;
}

void dw8_crash_register_vk_breadcrumbs(const void *gpu_slots, uint32_t slot_count,
                                       const void *cpu_draw_ring, uint32_t draw_ring_cap) {
    __atomic_store_n(&g_vk_gpu_slots, gpu_slots, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vk_gpu_slot_count, slot_count, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vk_cpu_draw_ring, cpu_draw_ring, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vk_cpu_draw_cap, draw_ring_cap, __ATOMIC_RELEASE);
}

/* ---------- Crash / Hang Injection ---------- */

DW8_NO_ASAN __attribute__((noinline)) static void inject_segv_fault(void) {
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)0xDEAD0010u;
    (void)*p;
}

DW8_NO_ASAN __attribute__((noinline)) static void inject_x28_poison_fault(void) {
#if defined(__aarch64__)
    const uint64_t poison = 0xDEADBEEF00000000ULL;
    __asm__ volatile(
        "mov x28, %0\n"
        "mov x9, #0\n"
        "ldr x9, [x9]\n"
        :
        : "r"(poison)
        : "x28", "x9", "memory"
    );
#else
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)0xDEAD0028u;
    (void)*p;
#endif
}

int dw8_crash_inject(const char *mode) {
    if (!mode || !mode[0]) return -1;
    if (strcmp(mode, "segv") == 0) {
        inject_segv_fault();
        return 0;
    }
    if (strcmp(mode, "abrt") == 0 || strcmp(mode, "abort") == 0) {
        abort();
        return 0;
    }
    if (strcmp(mode, "hang") == 0) {
        int wd_sig = dw8_watchdog_signum();
        if (wd_sig < 0) return -1;
        (void)syscall(SYS_tgkill, getpid(), get_tid_safe(), wd_sig);
        return 0;
    }
    if (strcmp(mode, "x28_poison") == 0) {
        inject_x28_poison_fault();
        return 0;
    }
    return -1;
}
