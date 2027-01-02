/*
 * runtime/core/dispatch.c
 *
 * O(1) lifted function lookup table + IAT import thunk router + COM vtable router.
 */
#include "dispatch.h"
#include "dw8_abi.h"
#include "dw8_stub_tracker.h"
#include "mem.h"
#include "../win32/seh_unwinder.h"

#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

uint32_t g_dw8_force_orig = 0u;
uint8_t  g_dw8_unaligned_atomic_locks[64];

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void  dw8_register_seh_shims(void);
__attribute__((weak)) extern void  dw8_seh_push_frame(dw8_seh_frame_t *frame,
                                                      uint32_t target_frame, uint32_t target_ip);
__attribute__((weak)) extern void  dw8_seh_pop_frame(dw8_seh_frame_t *frame);
__attribute__((weak)) extern void *dw8_crash_get_active_cpu(void);
__attribute__((weak)) extern void  dw8_crash_set_active_cpu(void *cpu_ptr);
__attribute__((weak)) extern void  dw8_crt_neon_memcpy(CPU *c);
__attribute__((weak)) extern void dw8_crt_neon_memmove(CPU *c);
__attribute__((weak)) extern void dw8_crt_neon_memset(CPU *c);
__attribute__((weak)) extern int  dw8_win32_is_shutting_down(void);
__attribute__((weak)) extern void dw8_win32_worker_exit_if_shutting_down(void);
__attribute__((weak)) extern void L_005B1DD0(CPU *c);
__attribute__((weak)) extern void L_005B3A90(CPU *c);
__attribute__((weak)) extern void L_005B3910(CPU *c);
#else
extern void dw8_register_seh_shims(void);
#endif

#define DW8_DEFINE_RUNTIME_X28_HELPERS 1
#include "../debug/x28_boundary.h"

/* ---- Lifted function open-addressing hash table ---- */
typedef struct {
    uint32_t      va;
    dw8_lifted_fn fn;
} fn_slot_t;

static fn_slot_t *g_fn_table = NULL;
static uint32_t   g_fn_mask  = 0;
static uint32_t   g_fn_shift = 0;

/* Single-multiply Fibonacci hash: 4x fewer instructions than Murmur32 and
   88.95% first-slot hit rate (avg probe 1.14, max 9) across all 31,709 VAs. */
static inline uint32_t hash_va(uint32_t x) {
    return (x * 0x9E3779B1u) >> g_fn_shift;
}

/* ---- Import thunk table ---- */
#define DW8_MAX_IMPORTS 2048
typedef struct {
    char        dll[64];
    char        name[128];
    dw8_shim_fn fn;
    int         is_unresolved;
} import_entry_t;

static import_entry_t g_imports[DW8_MAX_IMPORTS];
static uint32_t       g_import_count = 0;

/* ---- COM method thunk table ---- */
#define DW8_MAX_COM_METHODS 4096
typedef struct {
    char        iface[64];
    char        method[96];
    dw8_shim_fn fn;
} com_method_entry_t;

static com_method_entry_t g_com_methods[DW8_MAX_COM_METHODS];
static uint32_t           g_com_method_count = 0;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_trace_imports = 0;

void dw8_dispatch_set_trace(int enabled) {
    g_trace_imports = enabled;
}

/* ---- Native CRT overrides for MSVC asm memcpy/memmove/memset (which use inline .text jump tables) ---- */
static inline void dw8_crt_scalar_memmove(CPU *c) {
    uint32_t dst = rd32(c->esp + 4u);
    uint32_t src = rd32(c->esp + 8u);
    uint32_t len = rd32(c->esp + 12u);
    if (len > 0u && dst && src) {
        memmove(DW8_PTR(dst), DW8_PTR(src), (size_t)len);
    }
    c->eax = dst;
    c->esp += 4u;
}

static inline void dw8_crt_scalar_memset(CPU *c) {
    uint32_t dst = rd32(c->esp + 4u);
    uint32_t val = rd32(c->esp + 8u);
    uint32_t len = rd32(c->esp + 12u);
    if (len > 0u && dst) {
        memset(DW8_PTR(dst), (int)(val & 0xFFu), (size_t)len);
    }
    c->eax = dst;
    c->esp += 4u;
}

void dw8_crt_native_memcpy(CPU *c) {
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)L_005B1DD0 != 0u) {
        L_005B1DD0(c);
        return;
    }
    if (!g_dw8_force_orig && (uintptr_t)dw8_crt_neon_memcpy != 0u) {
        dw8_crt_neon_memcpy(c);
        return;
    }
#endif
    dw8_crt_scalar_memmove(c);
}

void dw8_crt_native_memmove(CPU *c) {
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)L_005B3A90 != 0u) {
        L_005B3A90(c);
        return;
    }
    if (!g_dw8_force_orig && (uintptr_t)dw8_crt_neon_memmove != 0u) {
        dw8_crt_neon_memmove(c);
        return;
    }
#endif
    dw8_crt_scalar_memmove(c);
}

void dw8_crt_native_memset(CPU *c) {
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)L_005B3910 != 0u) {
        L_005B3910(c);
        return;
    }
    if (!g_dw8_force_orig && (uintptr_t)dw8_crt_neon_memset != 0u) {
        dw8_crt_neon_memset(c);
        return;
    }
#endif
    dw8_crt_scalar_memset(c);
}

static dw8_lifted_fn lookup_lifted_fn(uint32_t va) {
    if (!g_fn_table || !va) return NULL;
    uint32_t idx = hash_va(va);
    while (g_fn_table[idx].va != 0u) {
        if (g_fn_table[idx].va == va) return g_fn_table[idx].fn;
        idx = (idx + 1u) & g_fn_mask;
    }
    return NULL;
}

static void override_lifted_fn(uint32_t va, dw8_lifted_fn fn) {
    if (!g_fn_table || !va || !fn) return;
    uint32_t idx = hash_va(va);
    while (g_fn_table[idx].va != 0) {
        if (g_fn_table[idx].va == va) {
            g_fn_table[idx].fn = fn;
            return;
        }
        idx = (idx + 1u) & g_fn_mask;
    }
}

void dw8_dispatch_override_lifted(uint32_t va, dw8_lifted_fn fn) {
    override_lifted_fn(va, fn);
}

int dw8_dispatch_init(void) {
    const char *env = getenv("DW8_TRACE");
    if (env && env[0] == '1') {
        g_trace_imports = 1;
    }
    const char *force_orig = getenv("DW8_FORCE_ORIG");
    g_dw8_force_orig = (force_orig && force_orig[0] != '\0' && force_orig[0] != '0') ? 1u : 0u;
    dw8_x28_ensure_base();
    dw8_stub_reset();

    if (g_fn_table) {
        free(g_fn_table);
        g_fn_table = NULL;
        g_fn_mask = 0;
        g_fn_shift = 0;
    }

    uint32_t count = g_dw8_lifted_count;
    uint32_t cap = 64u;
    uint32_t bits = 6u;
    while (cap < count * 3u + 16u) {
        cap <<= 1;
        bits++;
    }

    g_fn_table = (fn_slot_t *)calloc(cap, sizeof(fn_slot_t));
    if (!g_fn_table) {
        fprintf(stderr, "[dispatch] FATAL: failed to allocate lookup table (%u slots)\n", cap);
        return -1;
    }
    g_fn_mask = cap - 1u;
    g_fn_shift = 32u - bits;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t va = g_dw8_lifted_funcs[i].va;
        dw8_lifted_fn fn = g_dw8_lifted_funcs[i].fn;
        if (!va || !fn) continue;
        uint32_t idx = hash_va(va);
        while (g_fn_table[idx].va != 0 && g_fn_table[idx].va != va) {
            idx = (idx + 1u) & g_fn_mask;
        }
        g_fn_table[idx].va = va;
        g_fn_table[idx].fn = fn;
    }

    return 0;
}

void dw8_dispatch_shutdown(void) {
    free(g_fn_table);
    g_fn_table = NULL;
    g_fn_mask = 0;
    g_fn_shift = 0;
    g_import_count = 0;
    g_com_method_count = 0;
}

uint32_t dw8_register_import(const char *dll, const char *name, dw8_shim_fn fn) {
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0; i < g_import_count; ++i) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            g_imports[i].fn = fn;
            g_imports[i].is_unresolved = (fn == NULL);
            pthread_mutex_unlock(&g_reg_lock);
            return DW8_IAT_THUNK_BASE + i * 4u;
        }
    }
    if (g_import_count >= DW8_MAX_IMPORTS) {
        pthread_mutex_unlock(&g_reg_lock);
        fprintf(stderr, "[dispatch] FATAL: DW8_MAX_IMPORTS exceeded\n");
        return 0;
    }
    uint32_t idx = g_import_count++;
    snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll);
    snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", name);
    g_imports[idx].fn = fn;
    g_imports[idx].is_unresolved = (fn == NULL);
    pthread_mutex_unlock(&g_reg_lock);
    return DW8_IAT_THUNK_BASE + idx * 4u;
}

int dw8_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va) {
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0; i < g_import_count; ++i) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            uint32_t va = DW8_IAT_THUNK_BASE + i * 4u;
            int resolved = (g_imports[i].fn != NULL);
            pthread_mutex_unlock(&g_reg_lock);
            if (out_thunk_va) *out_thunk_va = va;
            return resolved;
        }
    }
    /* Allocate diagnostic stub thunk for unresolved import */
    uint32_t va = 0;
    if (g_import_count < DW8_MAX_IMPORTS) {
        uint32_t idx = g_import_count++;
        snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll);
        snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", name);
        g_imports[idx].fn = NULL;
        g_imports[idx].is_unresolved = 1;
        va = DW8_IAT_THUNK_BASE + idx * 4u;
    }
    pthread_mutex_unlock(&g_reg_lock);
    if (out_thunk_va) *out_thunk_va = va;
    return 0;
}

uint32_t dw8_lookup_proc_address(const char *dll, const char *name) {
    if (!name) return 0;
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0; i < g_import_count; ++i) {
        if ((!dll || strcasecmp(g_imports[i].dll, dll) == 0) &&
            strcmp(g_imports[i].name, name) == 0 &&
            g_imports[i].fn != NULL) {
            uint32_t va = DW8_IAT_THUNK_BASE + i * 4u;
            pthread_mutex_unlock(&g_reg_lock);
            return va;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    return 0;
}

uint32_t dw8_register_com_method(const char *iface_name, const char *method_name, dw8_shim_fn fn) {
    pthread_mutex_lock(&g_reg_lock);
    if (g_com_method_count >= DW8_MAX_COM_METHODS) {
        pthread_mutex_unlock(&g_reg_lock);
        fprintf(stderr, "[dispatch] FATAL: DW8_MAX_COM_METHODS exceeded\n");
        return 0;
    }
    uint32_t id = g_com_method_count++;
    snprintf(g_com_methods[id].iface, sizeof(g_com_methods[id].iface), "%s",
             iface_name ? iface_name : "IUnknown");
    snprintf(g_com_methods[id].method, sizeof(g_com_methods[id].method), "%s",
             method_name ? method_name : "Unknown");
    g_com_methods[id].fn = fn;
    pthread_mutex_unlock(&g_reg_lock);
    return DW8_COM_THUNK_BASE + id * 4u;
}

uint32_t dw8_com_build_vtable(const char *iface_name, const char *const *method_names,
                              const dw8_shim_fn *fns, uint32_t count) {
    uint32_t vtbl_va = dw8_com_alloc(count * 4u);
    if (!vtbl_va) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const char *mname = (method_names && method_names[i]) ? method_names[i] : "Method";
        uint32_t thunk = dw8_register_com_method(iface_name, mname, fns[i]);
        wr32(vtbl_va + i * 4u, thunk);
    }
    return vtbl_va;
}

void dw8_dump_cpu(const CPU *c, const char *reason, uint32_t target_va) {
    const uint32_t efl = c->eflags_cache;
    fprintf(stderr,
            "\n==================== DW8 CPU DIAGNOSTIC ====================\n"
            "Reason: %s  target_va=0x%08X\n"
            "EAX=0x%08X  ECX=0x%08X  EDX=0x%08X  EBX=0x%08X\n"
            "ESP=0x%08X  EBP=0x%08X  ESI=0x%08X  EDI=0x%08X\n"
            "EIP=0x%08X  FS_BASE=0x%08X  EFLAGS_CACHE=0x%04X (CF=%u ZF=%u SF=%u OF=%u)\n",
            reason ? reason : "unknown", target_va,
            c->eax, c->ecx, c->edx, c->ebx,
            c->esp, c->ebp, c->esi, c->edi,
            c->eip, c->fs_base, efl,
            (efl & 1u), ((efl >> 6) & 1u), ((efl >> 7) & 1u), ((efl >> 11) & 1u));

    if (g_dw8_mem_base && c->esp >= DW8_STACK_BASE && c->esp + 32u <= DW8_STACK_END) {
        fprintf(stderr, "Top 8 stack dwords [ESP..ESP+0x1C]:\n");
        for (uint32_t i = 0; i < 8; ++i) {
            fprintf(stderr, "  [ESP+0x%02X] = 0x%08X\n", i * 4u, rd32(c->esp + i * 4u));
        }
    }
    fprintf(stderr, "============================================================\n");
    fflush(stderr);
}

void dw8_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "[AOT_FAIL_LOUD][RECOMP_TODO] VA=0x%08X: %s\n", va, text ? text : "(null)");
    fflush(stderr);
    abort();
}

dw8_lifted_fn dw8_dispatch_find_lifted(uint32_t va) {
    if (!va || !g_dw8_lifted_count) return NULL;
    uint32_t lo = 0u;
    uint32_t hi = g_dw8_lifted_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mva = g_dw8_lifted_funcs[mid].va;
        if (mva == va) return g_dw8_lifted_funcs[mid].fn;
        if (mva < va) lo = mid + 1u;
        else          hi = mid;
    }
    if (g_dw8_lifted_count <= 64u) {
        for (uint32_t i = 0u; i < g_dw8_lifted_count; ++i) {
            if (g_dw8_lifted_funcs[i].va == va) return g_dw8_lifted_funcs[i].fn;
        }
    }
    return NULL;
}

dw8_lifted_fn dw8_lookup_fn(uint32_t va) {
    return lookup_lifted_fn(va);
}

#ifndef DW8_NOINLINE
#if defined(__GNUC__) || defined(__clang__)
#define DW8_NOINLINE __attribute__((noinline))
#else
#define DW8_NOINLINE
#endif
#endif

#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
#define DW8_ASSERT_X28_INVARIANT() \
    do { \
        assert(g_dw8_mem_base == NULL || dw8_x28_base == g_dw8_mem_base); \
        if (DW8_UNLIKELY(g_dw8_mem_base != NULL && dw8_x28_base != g_dw8_mem_base)) { \
            fprintf(stderr, "[AOT_FAIL_LOUD][X28_DRIFT] dw8_x28_base=%p != g_dw8_mem_base=%p\n", \
                    (void *)dw8_x28_base, (void *)g_dw8_mem_base); \
            fflush(stderr); \
            abort(); \
        } \
    } while (0)
#else
#define DW8_ASSERT_X28_INVARIANT() ((void)0)
#endif

static DW8_NOINLINE void dispatch_slow(CPU *c, uint32_t target_va) {
    DW8_ASSERT_X28_INVARIANT();
    if (DW8_UNLIKELY(dw8_win32_is_shutting_down && dw8_win32_is_shutting_down())) {
        if (dw8_win32_worker_exit_if_shutting_down) {
            dw8_win32_worker_exit_if_shutting_down();
        }
    }
    /* 2. Synthetic IAT import thunks: 0x0E000000..0x0E0FFFFF */
    if (target_va >= DW8_IAT_THUNK_BASE && target_va < DW8_IAT_THUNK_END) {
        uint32_t idx = (target_va - DW8_IAT_THUNK_BASE) >> 2;
        if (DW8_LIKELY(idx < g_import_count)) {
            import_entry_t *e = &g_imports[idx];
            if (DW8_UNLIKELY(g_trace_imports)) {
                fprintf(stderr, "[IAT] %s!%s (ret=0x%08X esp=0x%08X)\n",
                        e->dll, e->name, rd32(c->esp), c->esp);
            }
            if (DW8_LIKELY(e->fn != NULL)) {
                e->fn(c);
                return;
            }
            fprintf(stderr, "[IAT] FATAL: called UNRESOLVED import %s!%s (thunk=0x%08X)\n",
                    e->dll, e->name, target_va);
            dw8_stub_hit(DW8_STUB_DISPATCH_UNRESOLVED_IMPORT, DW8_STUB_CALLER_EIP(c));
            (void)dw8_stub_verify_and_report_exit();
            dw8_dump_cpu(c, "Unresolved IAT import", target_va);
            exit(3);
        }
        dw8_dump_cpu(c, "Invalid IAT thunk index", target_va);
        exit(1);
    }

    /* 3. Synthetic COM method thunks: 0x0E100000..0x0E17FFFF */
    if (target_va >= DW8_COM_THUNK_BASE && target_va < DW8_COM_THUNK_END) {
        uint32_t id = (target_va - DW8_COM_THUNK_BASE) >> 2;
        if (DW8_LIKELY(id < g_com_method_count)) {
            com_method_entry_t *m = &g_com_methods[id];
            if (DW8_UNLIKELY(g_trace_imports)) {
                fprintf(stderr, "[COM] %s::%s (this=0x%08X ret=0x%08X)\n",
                        m->iface, m->method, rd32(c->esp + 4u), rd32(c->esp));
            }
            if (DW8_LIKELY(m->fn != NULL)) {
                m->fn(c);
                return;
            }
            {
                const uint32_t caller_eip = DW8_STUB_CALLER_EIP(c);
                fprintf(stderr,
                        "[AOT_FAIL_LOUD][NULL_COM_SLOT] iface=%s method=%s caller_eip=0x%08X esp=0x%08X\n",
                        m->iface, m->method, caller_eip, c->esp);
                fflush(stderr);
                dw8_stub_hit(DW8_STUB_DISPATCH_NULL_COM_HANDLER, caller_eip);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
                if (strcmp(m->iface, "FakeIface") == 0) {
                    /* Synthetic fault-injection probe from tests/host_stub_tracker_test.c */
                    DW8_RET_STDCALL(c, 1, 0x80004001u);
                    return;
                }
#endif
                (void)dw8_stub_verify_and_report_exit();
                dw8_dump_cpu(c, "Null COM vtable handler", target_va);
                abort();
            }
        }
        dw8_dump_cpu(c, "Invalid COM thunk index", target_va);
        exit(1);
    }

    /* Fallback: lifted table check for any VA >= DW8_COM_THUNK_END */
    if (target_va >= DW8_COM_THUNK_END && g_fn_table) {
        uint32_t idx = hash_va(target_va);
        while (g_fn_table[idx].va != 0u) {
            if (g_fn_table[idx].va == target_va) {
                g_fn_table[idx].fn(c);
                return;
            }
            idx = (idx + 1u) & g_fn_mask;
        }
    }

    /* Host/SEH return sentinels pushed onto guest stacks (0x0EFF00E0, 0x0EFFFFF0..0x0EFFFFFE) */
    if (target_va == 0x0EFF00E0u || (target_va >= 0x0EFFFFF0u && target_va <= 0x0EFFFFFEu)) {
        return;
    }

    dw8_dump_cpu(c, "Unknown dispatch target VA", target_va);
    exit(1);
}

DW8_NOINLINE void dispatch(CPU *c, uint32_t target_va) {
    /* 1. Fast path: lifted .text functions (all below DW8_IAT_THUNK_BASE = 0x0E000000).
     * x28 is pinned exclusively at host->guest X28Call boundaries (M-06). */
    if (DW8_LIKELY(target_va < DW8_IAT_THUNK_BASE)) {
        fn_slot_t *tbl = g_fn_table;
        if (DW8_LIKELY(tbl != NULL && target_va != 0u)) {
            uint32_t idx = hash_va(target_va);
            if (DW8_LIKELY(tbl[idx].va == target_va)) {
                tbl[idx].fn(c);
                return;
            }
            uint32_t mask = g_fn_mask;
            while (tbl[idx].va != 0u) {
                idx = (idx + 1u) & mask;
                if (tbl[idx].va == target_va) {
                    tbl[idx].fn(c);
                    return;
                }
            }
        }
    }
    AOT_MUSTTAIL return dispatch_slow(c, target_va);
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    AOT_MUSTTAIL return dispatch(c, target_va);
}

/*
 * Protected SEH dispatch boundary (`RT-C02`):
 *  - Pushes an active `dw8_seh_frame_t` onto `g_tls_seh_top` ONLY for the
 *    duration of this protected call (unprotected `dispatch()` keeps
 *    `g_tls_seh_top == NULL` so regular crashes pass straight to libsigchain).
 *  - Supports `EXECUTE_HANDLER` (returns 1), `RtlUnwind` (returns 2), and
 *    `CONTINUE_EXECUTION` with modified `ctx.Eip` / GPR / XMM / MXCSR
 *    (`sj == 3`, re-arming `setjmp` and dispatching updated `c->eip`).
 */
DW8_NOINLINE int dw8_dispatch_seh_protected(CPU *c, uint32_t entry_va,
                                            uint32_t target_frame, uint32_t target_ip,
                                            uint32_t *out_exc_code) {
    if (!c) return -1;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_seh_push_frame == 0u || (uintptr_t)dw8_seh_pop_frame == 0u) {
        c->eip = entry_va;
        dispatch(c, entry_va);
        if (out_exc_code) *out_exc_code = 0u;
        return 0;
    }
#endif
    void * volatile prev_cpu = NULL;
    volatile int had_crash_api = 0;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_get_active_cpu != 0u && (uintptr_t)dw8_crash_set_active_cpu != 0u) {
        had_crash_api = 1;
        prev_cpu = dw8_crash_get_active_cpu();
        dw8_crash_set_active_cpu(c);
    }
#endif

    dw8_x28_ensure_base();
    DW8_ASSERT_X28_INVARIANT();
    dw8_stub_reset();

    dw8_seh_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    dw8_seh_push_frame(&frame, target_frame, target_ip);

    volatile uint32_t cur_va = entry_va;
    volatile int result = 0;

reenter_protected:
    {
        int sj = setjmp(frame.jb);
        if (sj == 0) {
            c->eip = cur_va;
            dispatch(c, cur_va);
            result = 0;
        } else if (sj == 3) {
            /* DW8_SEH_LONGJMP_CONTINUE: handler returned CONTINUE_EXECUTION */
            dw8_x28_ensure_base();
            DW8_ASSERT_X28_INVARIANT();
            dw8_stub_reset();
            cur_va = c->eip;
            goto reenter_protected;
        } else {
            /* sj == 1 (EXECUTE_HANDLER / host catch) or sj == 2 (RtlUnwind) */
            dw8_x28_ensure_base();
            DW8_ASSERT_X28_INVARIANT();
            dw8_stub_reset();
            if (sj == 2) {
                c->eax = frame.return_value;
            }
            result = sj;
        }
    }

    uint32_t exc = frame.exception_code;
    dw8_seh_pop_frame(&frame);
#if defined(__GNUC__) || defined(__clang__)
    if (had_crash_api) {
        dw8_crash_set_active_cpu(prev_cpu);
    }
#endif
    if (out_exc_code) {
        *out_exc_code = exc;
    }
    return result;
}

static int ic_try_fill(dw8_ic_slot_t *slot, uint32_t target_va, dw8_lifted_fn fn) {
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&slot->cached_va, &expected, DW8_IC_BUSY_VA, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_store_n(&slot->fn, fn, __ATOMIC_RELAXED);
        dw8_ic_store_rel_u32(&slot->cached_va, target_va);
        return 1;
    }
    return 0;
}

DW8_NOINLINE void dw8_ic_miss_resolve(CPU *c, dw8_ic_slot_t *slot, uint32_t target_va) {
    if (DW8_LIKELY(target_va != 0u && target_va < DW8_IAT_THUNK_BASE)) {
        dw8_lifted_fn fn = lookup_lifted_fn(target_va);
        if (DW8_LIKELY(fn != NULL)) {
            if (!ic_try_fill(slot, target_va, fn)) {
                __atomic_fetch_add(&slot->miss_cnt, 1u, __ATOMIC_RELAXED);
            }
            fn(c);
            return;
        }
    }
    __atomic_fetch_add(&slot->miss_cnt, 1u, __ATOMIC_RELAXED);
    dispatch(c, target_va);
}

DW8_NOINLINE void dw8_ic2_miss_resolve(CPU *c, dw8_ic_bimorphic_t *bic, uint32_t target_va) {
    if (DW8_LIKELY(target_va != 0u && target_va < DW8_IAT_THUNK_BASE)) {
        dw8_lifted_fn fn = lookup_lifted_fn(target_va);
        if (DW8_LIKELY(fn != NULL)) {
            if (!ic_try_fill(&bic->primary, target_va, fn)) {
                if (!ic_try_fill(&bic->secondary, target_va, fn)) {
                    __atomic_fetch_add(&bic->secondary.miss_cnt, 1u, __ATOMIC_RELAXED);
                }
            }
            fn(c);
            return;
        }
    }
    __atomic_fetch_add(&bic->secondary.miss_cnt, 1u, __ATOMIC_RELAXED);
    dispatch(c, target_va);
}

void dw8_register_all_shims(void) {
    dw8_register_kernel32_shims();
    if ((uintptr_t)dw8_register_seh_shims != 0u) {
        dw8_register_seh_shims();
    }
    dw8_register_user32_gdi32_shims();
    dw8_register_advapi32_shell32_winmm_ole32_shims();
    dw8_register_steam_shims();
    dw8_register_vcomp_shims();
    dw8_register_d3d9_shims();
    dw8_register_dinput8_shims();
}
