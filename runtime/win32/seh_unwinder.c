/*
 * runtime/win32/seh_unwinder.c
 *
 * SafeSEH table-driven SEH validator and RaiseException / RtlUnwind unwinder.
 * Reads LoadConfig SEHandlerTable entries populated by pe_loader.c, validates
 * every FS:[0] EXCEPTION_REGISTRATION_RECORD::Handler before dispatch, and
 * supports nested host setjmp/longjmp unwind recovery while preserving
 * dw8_hooks / _orig fallback compatibility.
 */
#define _POSIX_C_SOURCE 200809L

#include "seh_unwinder.h"
#include "../core/cpu_fpu_ext.h"
#include "../core/dispatch.h"
#include "../core/dw8_abi.h"
#include "../core/mem.h"
#include "../debug/dw8_crash_handler.h"
#include "../hooks/dw8_hooks.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DW8_SEH_RETURN_SENTINEL   0x0EFF00E0u
#define DW8_SEH_MAX_CHAIN_DEPTH   64
#define DW8_SEH_LONGJMP_UNHANDLED 1
#define DW8_SEH_LONGJMP_UNWIND    2
#define DW8_SEH_LONGJMP_CONTINUE  3

/* Win32 i386 CONTEXT_FULL | CONTEXT_FLOATING_POINT | CONTEXT_EXTENDED_REGISTERS */
#define DW8_CONTEXT_I386_ALL      0x0001002Fu

#if defined(__SANITIZE_ADDRESS__)
#define DW8_SEH_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DW8_SEH_HAS_ASAN 1
#endif
#endif

#ifdef DW8_SEH_HAS_ASAN
extern void __asan_handle_no_return(void);
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void *dw8_crash_get_active_cpu(void);
__attribute__((weak)) extern void  dw8_crash_register_seh_recovery_stub(uintptr_t stub_pc);
__attribute__((weak)) extern void  dw8_crash_publish_safeseh_snapshot(const uint32_t *sorted_vas,
                                                                      uint32_t count, int enabled);
__attribute__((weak)) extern void  dw8_crash_set_seh_frame_top(void *frame_top);
__attribute__((weak)) extern int   dw8_crash_is_seh_tramp_active(void);
__attribute__((weak)) extern int   dw8_crash_consume_seh_handoff(dw8_seh_sig_handoff_t *out);
__attribute__((weak)) extern void  dw8_crash_clear_seh_tramp_active(void);
#endif

void dw8_seh_signal_recovery_stub(void);

static void seh_ensure_recovery_stub_registered(void) {
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_register_seh_recovery_stub != 0u) {
        dw8_crash_register_seh_recovery_stub((uintptr_t)&dw8_seh_signal_recovery_stub);
    }
#endif
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void seh_register_stub_ctor(void) {
    seh_ensure_recovery_stub_registered();
}
#endif

static pthread_mutex_t g_safeseh_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_safeseh_vas[DW8_SEH_MAX_HANDLERS];
static uint32_t        g_safeseh_count   = 0u;
static int             g_safeseh_enabled = 0;

static _Thread_local dw8_seh_frame_t *g_tls_seh_top = NULL;

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

int dw8_seh_init_safeseh_table(const uint32_t *handler_vas, uint32_t count) {
    pthread_mutex_lock(&g_safeseh_lock);
    g_safeseh_count = 0u;
    g_safeseh_enabled = 0;
    if (handler_vas && count > 0u) {
        uint32_t n = (count > DW8_SEH_MAX_HANDLERS) ? DW8_SEH_MAX_HANDLERS : count;
        memcpy(g_safeseh_vas, handler_vas, (size_t)n * sizeof(uint32_t));
        qsort(g_safeseh_vas, n, sizeof(uint32_t), cmp_u32);
        /* Deduplicate sorted VAs */
        uint32_t out = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            if (g_safeseh_vas[i] == 0u) continue;
            if (out == 0u || g_safeseh_vas[i] != g_safeseh_vas[out - 1u]) {
                g_safeseh_vas[out++] = g_safeseh_vas[i];
            }
        }
        g_safeseh_count = out;
        g_safeseh_enabled = (out > 0u) ? 1 : 0;
    }
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_publish_safeseh_snapshot != 0u) {
        dw8_crash_publish_safeseh_snapshot(g_safeseh_vas, g_safeseh_count, g_safeseh_enabled);
    }
#endif
    pthread_mutex_unlock(&g_safeseh_lock);
    seh_ensure_recovery_stub_registered();
    return 0;
}

void dw8_seh_reset_safeseh_table(void) {
    pthread_mutex_lock(&g_safeseh_lock);
    g_safeseh_count = 0u;
    g_safeseh_enabled = 0;
    memset(g_safeseh_vas, 0, sizeof(g_safeseh_vas));
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_publish_safeseh_snapshot != 0u) {
        dw8_crash_publish_safeseh_snapshot(NULL, 0u, 0);
    }
#endif
    pthread_mutex_unlock(&g_safeseh_lock);
}

uint32_t dw8_seh_get_safeseh_count(void) {
    pthread_mutex_lock(&g_safeseh_lock);
    uint32_t c = g_safeseh_count;
    pthread_mutex_unlock(&g_safeseh_lock);
    return c;
}

int dw8_seh_is_safeseh_enabled(void) {
    pthread_mutex_lock(&g_safeseh_lock);
    int en = g_safeseh_enabled;
    pthread_mutex_unlock(&g_safeseh_lock);
    return en;
}

int dw8_seh_is_valid_handler(uint32_t handler_va) {
    if (handler_va < DW8_TEXT_START || handler_va >= DW8_TEXT_END) {
        return 0;
    }
    pthread_mutex_lock(&g_safeseh_lock);
    if (!g_safeseh_enabled || g_safeseh_count == 0u) {
        pthread_mutex_unlock(&g_safeseh_lock);
        return 1;
    }
    uint32_t lo = 0u;
    uint32_t hi = g_safeseh_count;
    int found = 0;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t v = g_safeseh_vas[mid];
        if (v == handler_va) {
            found = 1;
            break;
        }
        if (v < handler_va) lo = mid + 1u;
        else                hi = mid;
    }
    pthread_mutex_unlock(&g_safeseh_lock);
    return found;
}

void dw8_seh_push_frame(dw8_seh_frame_t *frame, uint32_t target_frame, uint32_t target_ip) {
    if (!frame) return;
    seh_ensure_recovery_stub_registered();
    frame->target_frame = target_frame;
    frame->target_ip = target_ip;
    frame->return_value = 0u;
    frame->exception_code = 0u;
    frame->active = 1;
    frame->prev = g_tls_seh_top;
    g_tls_seh_top = frame;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_set_seh_frame_top != 0u) {
        dw8_crash_set_seh_frame_top(g_tls_seh_top);
    }
#endif
}

void dw8_seh_pop_frame(dw8_seh_frame_t *frame) {
    if (!frame) return;
    if (g_tls_seh_top == frame) {
        g_tls_seh_top = frame->prev;
    } else {
        dw8_seh_frame_t **pp = &g_tls_seh_top;
        while (*pp && *pp != frame) {
            pp = &(*pp)->prev;
        }
        if (*pp == frame) {
            *pp = frame->prev;
        }
    }
    frame->active = 0;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_set_seh_frame_top != 0u) {
        dw8_crash_set_seh_frame_top(g_tls_seh_top);
    }
#endif
}

static int seh_is_valid_stack_ptr(const CPU *c, uint32_t va) {
    if ((va & 3u) != 0u || va < 0x10000u) return 0;
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        uint32_t top = FS_RD32(c, 0x04u);
        uint32_t bot = FS_RD32(c, 0x08u);
        if (top > bot && va >= bot && va + 8u <= top) return 1;
    }
    return (va >= DW8_STACK_BASE && va + 8u <= DW8_STACK_END);
}

static void seh_fill_context(const CPU *c, uint32_t ctx_va, uint32_t caller_esp, uint32_t caller_eip) {
    uint8_t *m = DW8_MEM_BASE_PTR;
    memset(DW8_PTR_M(m, ctx_va), 0, 0x2CCu);
    wr32(ctx_va + 0x00u, DW8_CONTEXT_I386_ALL); /* 0x0001002Fu */

    /* 1. FLOATING_SAVE_AREA (+0x1C..+0x8B, 112 B) & FXSAVE (+0xCC..+0x2CB, 512 B) */
    uint16_t fcw = cpu_get_fcw(c);
    uint32_t fsw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    uint32_t ftw16 = 0u;
    uint8_t  ftw8  = 0u;
    int      strict = dw8_x87_is_strict();
    uint32_t fx_va  = ctx_va + 0xCCu;

    for (uint32_t i = 0u; i < 8u; ++i) {
        int phys = (c->fpu_top + (int)i) & 7;
        uint32_t fs_slot = ctx_va + 0x38u + i * 10u;
        uint32_t fx_slot = fx_va  + 0x20u + i * 16u;
        uint32_t tag;
        if (strict) {
            dw8_fpu_ext_t ev = dw8_x87_get_ext(c, (int)i);
            uint64_t mant = 0;
            uint16_t se   = 0;
            _dw8_ext_to_f80_parts(ev, &mant, &se);
            unsigned char b[10];
            memcpy(b, &mant, 8);
            memcpy(b + 8, &se, 2);
            memcpy(DW8_PTR_M(m, fs_slot), b, 10);
            memcpy(DW8_PTR_M(m, fx_slot), b, 10);
            tag = _dw8_fpu_tag_from_f80(mant, se);
        } else {
            double dv = c->st[phys];
            _dw8_wrf80(m, fs_slot, dv);
            memcpy(DW8_PTR_M(m, fx_slot), DW8_PTR_M(m, fs_slot), 10);
            tag = _dw8_fpu_tag_from_f64(dv);
        }
        ftw16 |= (tag & 3u) << (2 * phys);
        if ((tag & 3u) != 3u) {
            ftw8 |= (uint8_t)(1u << phys);
        }
    }

    wr32(ctx_va + 0x1Cu, (uint32_t)fcw);
    wr32(ctx_va + 0x20u, fsw);
    wr32(ctx_va + 0x24u, ftw16);

    wr16(fx_va + 0x00u, fcw);
    wr16(fx_va + 0x02u, (uint16_t)fsw);
    wr8 (fx_va + 0x04u, ftw8);
    wr32(fx_va + 0x18u, cpu_get_mxcsr(c));
    wr32(fx_va + 0x1Cu, DW8_MXCSR_VALID_MASK);
    for (uint32_t i = 0u; i < 8u; ++i) {
        memcpy(DW8_PTR_M(m, fx_va + 0xA0u + i * 16u), &c->xmm[i], 16u);
    }

    /* 2. Segment, Integer & Control registers (+0x8C..+0xCB) */
    wr32(ctx_va + 0x8Cu, (uint32_t)c->gs);
    wr32(ctx_va + 0x90u, (uint32_t)(c->fs ? c->fs : 0x3Bu));
    wr32(ctx_va + 0x94u, (uint32_t)(c->es ? c->es : 0x23u));
    wr32(ctx_va + 0x98u, (uint32_t)(c->ds ? c->ds : 0x23u));
    wr32(ctx_va + 0x9Cu, c->edi);
    wr32(ctx_va + 0xA0u, c->esi);
    wr32(ctx_va + 0xA4u, c->ebx);
    wr32(ctx_va + 0xA8u, c->edx);
    wr32(ctx_va + 0xACu, c->ecx);
    wr32(ctx_va + 0xB0u, c->eax);
    wr32(ctx_va + 0xB4u, c->ebp);
    wr32(ctx_va + 0xB8u, caller_eip);
    wr32(ctx_va + 0xBCu, (uint32_t)(c->cs ? c->cs : 0x23u));
    wr32(ctx_va + 0xC0u, eflags_pack(c));
    wr32(ctx_va + 0xC4u, caller_esp);
    wr32(ctx_va + 0xC8u, (uint32_t)(c->ss ? c->ss : 0x23u));
}

static void seh_restore_context(CPU *c, uint32_t ctx_va) {
    uint8_t *m = DW8_MEM_BASE_PTR;
    uint32_t cflags = rd32(ctx_va + 0x00u);

    if ((cflags & 0x02u) != 0u) {
        c->edi = rd32(ctx_va + 0x9Cu);
        c->esi = rd32(ctx_va + 0xA0u);
        c->ebx = rd32(ctx_va + 0xA4u);
        c->edx = rd32(ctx_va + 0xA8u);
        c->ecx = rd32(ctx_va + 0xACu);
        c->eax = rd32(ctx_va + 0xB0u);
    }
    if ((cflags & 0x01u) != 0u) {
        c->ebp = rd32(ctx_va + 0xB4u);
        c->eip = rd32(ctx_va + 0xB8u);
        eflags_unpack(c, rd32(ctx_va + 0xC0u));
        c->esp = rd32(ctx_va + 0xC4u);
    }
    if ((cflags & 0x08u) != 0u) {
        uint16_t fcw = rd16(ctx_va + 0x1Cu);
        uint16_t fsw = rd16(ctx_va + 0x20u);
        cpu_set_fcw(c, fcw);
        c->fpu_top = (int)((fsw >> 11) & 7u);
        c->fpu_sw  = (uint32_t)fsw;
        if (dw8_x87_is_strict()) {
            for (uint32_t i = 0u; i < 8u; ++i) {
                dw8_x87_set_ext(c, (int)i, _dw8_rdf80_ext(m, ctx_va + 0x38u + i * 10u));
            }
        } else {
            for (uint32_t i = 0u; i < 8u; ++i) {
                dw8_x87_set_ext(c, (int)i, (dw8_fpu_ext_t)_dw8_rdf80(m, ctx_va + 0x38u + i * 10u));
            }
        }
    }
    if ((cflags & 0x20u) != 0u) {
        uint32_t fx_va = ctx_va + 0xCCu;
        op_ldmxcsr(c, rd32(fx_va + 0x18u));
        for (uint32_t i = 0u; i < 8u; ++i) {
            memcpy(&c->xmm[i], DW8_PTR_M(m, fx_va + 0xA0u + i * 16u), 16u);
        }
        if ((cflags & 0x08u) == 0u) {
            uint16_t fcw = rd16(fx_va + 0x00u);
            uint16_t fsw = rd16(fx_va + 0x02u);
            cpu_set_fcw(c, fcw);
            c->fpu_top = (int)((fsw >> 11) & 7u);
            c->fpu_sw  = (uint32_t)fsw;
            for (uint32_t i = 0u; i < 8u; ++i) {
                dw8_x87_set_ext(c, (int)i, _dw8_rdf80_ext(m, fx_va + 0x20u + i * 16u));
            }
        }
    }
}

static void seh_clear_tramp_guard(void) {
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_clear_seh_tramp_active != 0u) {
        dw8_crash_clear_seh_tramp_active();
    }
#endif
}

static uint32_t seh_invoke_handler(CPU *c, uint32_t handler_va,
                                   uint32_t rec_va, uint32_t frame_va,
                                   uint32_t ctx_va, uint32_t disp_ctx_va) {
    /* Guest SEH handler signature (__cdecl):
     * EXCEPTION_DISPOSITION handler(EXCEPTION_RECORD *, void *EstablisherFrame,
     *                               CONTEXT *, void *DispatcherContext) */
    uint32_t saved_esp = c->esp;
    push32(c, disp_ctx_va);
    push32(c, ctx_va);
    push32(c, frame_va);
    push32(c, rec_va);
    push32(c, DW8_SEH_RETURN_SENTINEL);
    dispatch(c, handler_va);
    uint32_t disp = c->eax;
    c->esp = saved_esp;
    return disp;
}

static int seh_use_orig_fallback(void) {
    if (g_dw8_force_orig) return 1;
    if (dw8_hook_is_disabled("seh")) return 1;
    return 0;
}

DW8_WEAK_SYM void dw8_seh_raise_exception_orig(CPU *c) {
    uint32_t code = DW8_ARG(c, 0);
    uint32_t flags = DW8_ARG(c, 1);
    if (code == 0x406D1388u) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }
    fprintf(stderr, "[seh_orig] RaiseException(code=0x%08X, flags=0x%X)\n", code, flags);
    DW8_RET_STDCALL_VOID(c, 4);
}

DW8_WEAK_SYM void dw8_seh_rtl_unwind_orig(CPU *c) {
    uint32_t target_frame = DW8_ARG(c, 0);
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        if (target_frame == 0u || target_frame == 0xFFFFFFFFu) {
            FS_WR32(c, 0x00u, 0xFFFFFFFFu);
        } else if (seh_is_valid_stack_ptr(c, target_frame)) {
            FS_WR32(c, 0x00u, target_frame);
        }
    }
    DW8_RET_STDCALL_VOID(c, 4);
}

void dw8_seh_raise_exception(CPU *c) {
    if (seh_use_orig_fallback()) {
        dw8_seh_raise_exception_orig(c);
        return;
    }

    uint32_t code    = DW8_ARG(c, 0);
    uint32_t flags   = DW8_ARG(c, 1);
    uint32_t nargs   = DW8_ARG(c, 2);
    uint32_t args_va = DW8_ARG(c, 3);

    /* Ignore MS_VC_EXCEPTION (0x406D1388 = SetThreadName) quietly */
    if (code == 0x406D1388u) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }

    uint32_t caller_eip = (c && c->esp) ? rd32(c->esp) : 0u;
    uint32_t caller_esp = c->esp + 20u; /* after stdcall 4 args + ret addr */

    fprintf(stderr, "[seh] RaiseException(code=0x%08X, flags=0x%X, nargs=%u, caller=0x%08X)\n",
            code, flags, nargs, caller_eip);

    if (!c || !g_dw8_mem_base || c->fs_base < DW8_TIB_BASE || c->fs_base >= DW8_TIB_END) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }

    /* Allocate temporary EXCEPTION_RECORD (80B) + CONTEXT (716B) + DispatcherContext (16B) on guest stack */
    uint32_t saved_esp = c->esp;
    if (c->esp < DW8_STACK_BASE + 0x400u) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }

    c->esp -= 0x380u;
    uint32_t rec_va      = c->esp + 0x20u;
    uint32_t ctx_va      = c->esp + 0x80u;
    uint32_t disp_ctx_va = c->esp + 0x350u;

    memset(DW8_PTR(rec_va), 0, 80u);
    wr32(rec_va + 0x00u, code);
    wr32(rec_va + 0x04u, flags);
    wr32(rec_va + 0x08u, 0u);
    wr32(rec_va + 0x0Cu, caller_eip);
    uint32_t clamped_nargs = (nargs > 15u) ? 15u : nargs;
    wr32(rec_va + 0x10u, clamped_nargs);
    if (args_va >= 0x10000u && clamped_nargs > 0u) {
        for (uint32_t i = 0u; i < clamped_nargs; ++i) {
            wr32(rec_va + 0x14u + i * 4u, rd32(args_va + i * 4u));
        }
    }

    seh_fill_context(c, ctx_va, caller_esp, caller_eip);
    memset(DW8_PTR(disp_ctx_va), 0, 16u);

    uint32_t cur = FS_RD32(c, 0x00u);
    int handled = 0;
    for (int depth = 0; depth < DW8_SEH_MAX_CHAIN_DEPTH &&
                        cur != 0xFFFFFFFFu &&
                        seh_is_valid_stack_ptr(c, cur); ++depth) {
        uint32_t next    = rd32(cur + 0u);
        uint32_t handler = rd32(cur + 4u);

        if (!dw8_seh_is_valid_handler(handler)) {
            fprintf(stderr, "[seh] SafeSEH blocked unregistered handler 0x%08X at frame 0x%08X\n",
                    handler, cur);
            break;
        }

        uint32_t disp = seh_invoke_handler(c, handler, rec_va, cur, ctx_va, disp_ctx_va);
        if (disp == DW8_EXCEPTION_CONTINUE_EXECUTION) {
            if ((flags & DW8_EXCEPTION_NONCONTINUABLE) == 0u) {
                seh_restore_context(c, ctx_va);
                handled = 1;
                if (c->eip != caller_eip) {
                    if (g_tls_seh_top && g_tls_seh_top->active) {
                        longjmp(g_tls_seh_top->jb, DW8_SEH_LONGJMP_CONTINUE);
                    }
                    dispatch(c, c->eip);
                }
                return;
            }
            break;
        }
        if (next <= cur && next != 0xFFFFFFFFu) {
            break;
        }
        cur = next;
    }

    c->esp = saved_esp;

    /* Check host unwind frame stack (if a setjmp try/catch frame matches) */
    if (!handled && g_tls_seh_top && g_tls_seh_top->active) {
        dw8_seh_frame_t *f = g_tls_seh_top;
        f->exception_code = code;
        longjmp(f->jb, 1);
    }

    if (!handled && ((flags & DW8_EXCEPTION_NONCONTINUABLE) != 0u || code == 0xE06D7363u)) {
        dw8_dump_cpu(c, "SafeSEH RaiseException unhandled", code);
    }
    DW8_RET_STDCALL_VOID(c, 4);
}

void dw8_seh_rtl_unwind(CPU *c) {
    if (seh_use_orig_fallback()) {
        dw8_seh_rtl_unwind_orig(c);
        return;
    }

    uint32_t target_frame = DW8_ARG(c, 0);
    uint32_t target_ip    = DW8_ARG(c, 1);
    uint32_t exc_rec      = DW8_ARG(c, 2);
    uint32_t ret_val      = DW8_ARG(c, 3);

    fprintf(stderr, "[seh] RtlUnwind(frame=0x%08X, ip=0x%08X, rec=0x%08X, ret=0x%08X)\n",
            target_frame, target_ip, exc_rec, ret_val);

    if (!c || !g_dw8_mem_base || c->fs_base < DW8_TIB_BASE || c->fs_base >= DW8_TIB_END) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }

    uint32_t saved_esp = c->esp;
    uint32_t synth_rec_va = 0u;
    uint32_t ctx_va = 0u;
    uint32_t disp_ctx_va = 0u;

    if (c->esp >= DW8_STACK_BASE + 0x400u) {
        c->esp -= 0x380u;
        synth_rec_va = c->esp + 0x20u;
        ctx_va       = c->esp + 0x80u;
        disp_ctx_va  = c->esp + 0x350u;

        if (exc_rec != 0u && exc_rec >= 0x10000u) {
            memcpy(DW8_PTR(synth_rec_va), DW8_PTR(exc_rec), 80u);
        } else {
            memset(DW8_PTR(synth_rec_va), 0, 80u);
            wr32(synth_rec_va + 0x00u, 0xC0000027u); /* STATUS_UNWIND */
        }
        uint32_t cur_flags = rd32(synth_rec_va + 0x04u);
        cur_flags |= DW8_EXCEPTION_UNWINDING;
        if (target_frame == 0u || target_frame == 0xFFFFFFFFu) {
            cur_flags |= DW8_EXCEPTION_EXIT_UNWIND;
        }
        wr32(synth_rec_va + 0x04u, cur_flags);
        seh_fill_context(c, ctx_va, saved_esp + 20u, target_ip);
        memset(DW8_PTR(disp_ctx_va), 0, 16u);
    }

    uint32_t cur = FS_RD32(c, 0x00u);
    for (int depth = 0; depth < DW8_SEH_MAX_CHAIN_DEPTH &&
                        cur != 0xFFFFFFFFu &&
                        seh_is_valid_stack_ptr(c, cur); ++depth) {
        if (target_frame != 0u && target_frame != 0xFFFFFFFFu &&
            (cur == target_frame || cur > target_frame)) {
            break;
        }

        uint32_t next    = rd32(cur + 0u);
        uint32_t handler = rd32(cur + 4u);

        if (dw8_seh_is_valid_handler(handler) && synth_rec_va != 0u) {
            (void)seh_invoke_handler(c, handler, synth_rec_va, cur, ctx_va, disp_ctx_va);
        } else if (!dw8_seh_is_valid_handler(handler)) {
            fprintf(stderr, "[seh] SafeSEH blocked unregistered unwind handler 0x%08X at frame 0x%08X\n",
                    handler, cur);
            FS_WR32(c, 0x00u, (next != 0u) ? next : 0xFFFFFFFFu);
            break;
        }

        /* Unlink visited registration frame */
        FS_WR32(c, 0x00u, (next != 0u) ? next : 0xFFFFFFFFu);
        if (next <= cur && next != 0xFFFFFFFFu) {
            break;
        }
        cur = next;
    }

    if (target_frame == 0u || target_frame == 0xFFFFFFFFu) {
        FS_WR32(c, 0x00u, 0xFFFFFFFFu);
    } else if (seh_is_valid_stack_ptr(c, target_frame)) {
        FS_WR32(c, 0x00u, target_frame);
    }

    uint32_t unwound_exc_code = (synth_rec_va != 0u) ? rd32(synth_rec_va + 0x00u) : 0xC0000027u;
    c->esp = saved_esp;

    /* Check host unwind frame stack for matching target_frame / target_ip */
    for (dw8_seh_frame_t *f = g_tls_seh_top; f != NULL; f = f->prev) {
        if (f->active &&
            ((f->target_frame != 0u && f->target_frame == target_frame) ||
             (f->target_ip != 0u && f->target_ip == target_ip))) {
            f->return_value = ret_val;
            f->exception_code = unwound_exc_code;
            seh_clear_tramp_guard();
            longjmp(f->jb, DW8_SEH_LONGJMP_UNWIND);
        }
    }
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_is_seh_tramp_active != 0u &&
        dw8_crash_is_seh_tramp_active() &&
        g_tls_seh_top != NULL && g_tls_seh_top->active) {
        dw8_seh_frame_t *f = g_tls_seh_top;
        f->return_value = ret_val;
        f->exception_code = unwound_exc_code;
        seh_clear_tramp_guard();
        longjmp(f->jb, DW8_SEH_LONGJMP_UNWIND);
    }
#endif

    DW8_RET_STDCALL(c, 4, ret_val);
}

static uint32_t seh_sig_to_win32_code(int sig, int si_code) {
    if (sig == SIGFPE) {
#ifdef FPE_INTDIV
        if (si_code == FPE_INTDIV) return 0xC0000094u; /* STATUS_INTEGER_DIVIDE_BY_ZERO */
#endif
#ifdef FPE_INTOVF
        if (si_code == FPE_INTOVF) return 0xC0000095u; /* STATUS_INTEGER_OVERFLOW */
#endif
#ifdef FPE_FLTINV
        if (si_code == FPE_FLTINV) return 0xC0000090u; /* STATUS_FLOAT_INVALID_OPERATION */
#endif
#ifdef FPE_FLTOVF
        if (si_code == FPE_FLTOVF) return 0xC0000091u; /* STATUS_FLOAT_OVERFLOW */
#endif
#ifdef FPE_FLTUND
        if (si_code == FPE_FLTUND) return 0xC0000093u; /* STATUS_FLOAT_UNDERFLOW */
#endif
        return 0xC000008Eu; /* STATUS_FLOAT_DIVIDE_BY_ZERO */
    }
#ifdef SIGBUS
    if (sig == SIGBUS) {
        return 0xC0000005u; /* STATUS_ACCESS_VIOLATION */
    }
#endif
    return 0xC0000005u; /* STATUS_ACCESS_VIOLATION */
}

/*
 * Hardware signal SEH recovery stub (entered on normal thread stack via
 * ucontext redirect ONLY when g_tls_seh_top != NULL and all RT-C02 predicates
 * pass). Never returns: always exits via longjmp to the active dw8_seh_frame_t
 * (or abort() if unreachable invariant violated).
 */
void dw8_seh_signal_recovery_stub(void) {
#ifdef DW8_SEH_HAS_ASAN
    __asan_handle_no_return();
#endif
    dw8_x28_ensure_base();

    dw8_seh_sig_handoff_t ho;
    memset(&ho, 0, sizeof(ho));
    int have_ho = 0;
    CPU *c = NULL;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_consume_seh_handoff != 0u) {
        have_ho = dw8_crash_consume_seh_handoff(&ho);
    }
    if ((uintptr_t)dw8_crash_get_active_cpu != 0u) {
        c = (CPU *)dw8_crash_get_active_cpu();
    }
#endif

    dw8_seh_frame_t *top_frame = g_tls_seh_top;
    if (!have_ho || !c || !g_dw8_mem_base || !top_frame || !top_frame->active) {
        seh_clear_tramp_guard();
        abort();
    }

    uint32_t code = seh_sig_to_win32_code(ho.sig, ho.si_code);
    uint32_t fault_eip = c->eip;
    uint32_t saved_esp = c->esp;

    if (c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END &&
        c->esp >= DW8_STACK_BASE + 0x400u && c->esp <= DW8_STACK_END) {
        c->esp -= 0x380u;
        uint32_t rec_va      = c->esp + 0x20u;
        uint32_t ctx_va      = c->esp + 0x80u;
        uint32_t disp_ctx_va = c->esp + 0x350u;

        memset(DW8_PTR(rec_va), 0, 80u);
        wr32(rec_va + 0x00u, code);
        wr32(rec_va + 0x04u, 0u);
        wr32(rec_va + 0x08u, 0u);
        wr32(rec_va + 0x0Cu, fault_eip);
        if (code == 0xC0000005u) {
            wr32(rec_va + 0x10u, 2u);
            wr32(rec_va + 0x14u, ho.access_type);
            wr32(rec_va + 0x18u, ho.fault_guest_va);
        } else {
            wr32(rec_va + 0x10u, 0u);
        }

        seh_fill_context(c, ctx_va, saved_esp, fault_eip);
        memset(DW8_PTR(disp_ctx_va), 0, 16u);

        uint32_t cur = FS_RD32(c, 0x00u);
        for (int depth = 0; depth < DW8_SEH_MAX_CHAIN_DEPTH &&
                            cur != 0xFFFFFFFFu &&
                            seh_is_valid_stack_ptr(c, cur); ++depth) {
            uint32_t next    = rd32(cur + 0u);
            uint32_t handler = rd32(cur + 4u);

            if (!dw8_seh_is_valid_handler(handler)) {
                break;
            }

            uint32_t disp = seh_invoke_handler(c, handler, rec_va, cur, ctx_va, disp_ctx_va);
            if (disp == DW8_EXCEPTION_CONTINUE_EXECUTION) {
                seh_restore_context(c, ctx_va);
                seh_clear_tramp_guard();
                longjmp(top_frame->jb, DW8_SEH_LONGJMP_CONTINUE);
            }
            if (next <= cur && next != 0xFFFFFFFFu) {
                break;
            }
            cur = next;
        }
    }

    c->esp = saved_esp;
    if (top_frame->target_frame != 0u &&
        (top_frame->target_frame == 0xFFFFFFFFu || seh_is_valid_stack_ptr(c, top_frame->target_frame))) {
        FS_WR32(c, 0x00u, top_frame->target_frame);
    }
    top_frame->exception_code = code;
    seh_clear_tramp_guard();
    longjmp(top_frame->jb, DW8_SEH_LONGJMP_UNHANDLED);
}

void dw8_register_seh_shims(void) {
    seh_ensure_recovery_stub_registered();
    dw8_register_import("KERNEL32.dll", "RaiseException", dw8_seh_raise_exception);
    dw8_register_import("KERNEL32.dll", "RtlUnwind",      dw8_seh_rtl_unwind);
    dw8_register_import("ntdll.dll",    "RtlUnwind",      dw8_seh_rtl_unwind);
}
