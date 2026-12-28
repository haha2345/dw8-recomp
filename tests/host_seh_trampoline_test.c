/*
 * tests/host_seh_trampoline_test.c
 *
 * M3.2 (WP-C1b / RT-C02) verification suite:
 *   1. Protected dw8_seh_frame_t hardware SIGSEGV -> SafeSEH handler, full 0x2CC
 *      CONTEXT (ContextFlags=0x0001002F: GPRs, x87 FLOATING_SAVE_AREA, FXSAVE
 *      MXCSR & XMM0..7), EXECUTE_HANDLER & RtlUnwind via longjmp (0 crash dumps).
 *   2. Protected SIGSEGV & software RaiseException -> CONTINUE_EXECUTION modifying
 *      ctx.Eip, GPRs, XMM0, and MXCSR -> resumes at new ctx.Eip via setjmp/dispatch
 *      boundary (including back-to-back hardware SIGSEGVs on the same thread).
 *   3. DW8_SEH_TRAMPOLINE=0 kill-switch: disables hardware signal ucontext redirect
 *      (falls through to dw8_fatal_sig_handler dump) while software RaiseException
 *      unwind continues working.
 *   4. Double-blind fault injections (forked child subprocesses):
 *        (a) Unprotected crash (g_tls_seh_top == NULL)
 *        (b) Non-SafeSEH handler VA in FS:[0]
 *        (c) Recursive SIGSEGV inside recovery stub / SEH handler
 *      All 3 stay 100% inside dw8_fatal_sig_handler, write untouched crash_*.txt,
 *      terminate with SIGSEGV, and perform zero stack/handler hijacking.
 */
#define _GNU_SOURCE

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../runtime/core/cpu.h"
#include "../runtime/core/cpu_fpu_ext.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/mem.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/win32/seh_unwinder.h"

/* Allow user SIGSEGV handler when compiled with -fsanitize=address */
const char *__asan_default_options(void) {
    return "handle_segv=0:allow_user_segv_handler=1:detect_leaks=0";
}

extern int dw8_dispatch_seh_protected(CPU *c, uint32_t entry_va,
                                      uint32_t target_frame, uint32_t target_ip,
                                      uint32_t *out_exc_code);

/* Stub subsystem registrations required when linking dispatch.c standalone */
void dw8_register_kernel32_shims(void) {}
void dw8_register_user32_gdi32_shims(void) {}
void dw8_register_advapi32_shell32_winmm_ole32_shims(void) {}
void dw8_register_steam_shims(void) {}
void dw8_register_vcomp_shims(void) {}
void dw8_register_d3d9_shims(void) {}
void dw8_register_dinput8_shims(void) {}

#if defined(__clang__) || defined(__GNUC__)
#define TEST_NO_ASAN __attribute__((no_sanitize("address")))
#else
#define TEST_NO_ASAN
#endif

/* Synthetic guest VAs inside DW8_TEXT_START..DW8_TEXT_END [0x00401000, 0x009D3000) */
#define VA_FAULT_UNWIND_SEARCH   0x00401100u
#define VA_FAULT_RTL_UNWIND      0x00401110u
#define VA_FAULT_CONT_EXEC       0x00401120u
#define VA_SW_RAISE_CONT_EXEC    0x00401130u
#define VA_SW_RAISE_UNWIND       0x00401140u
#define VA_RESUME_TARGET         0x00401200u
#define VA_HANDLER_INSPECT_SRCH  0x00401500u
#define VA_HANDLER_RTL_UNWIND    0x00401510u
#define VA_HANDLER_CONT_EXEC     0x00401520u
#define VA_HANDLER_RECURSIVE     0x00401530u
#define VA_HANDLER_UNREGISTERED  0x00401990u

typedef struct {
    volatile uint32_t handler_hits;
    volatile uint32_t unreg_hits;
    volatile uint32_t resume_hits;
    volatile uint32_t after_fault_ran;
    volatile uint32_t last_exc_code;
    volatile uint32_t last_fault_va;
    volatile uint32_t last_access_type;
    volatile uint32_t last_ctx_flags;
    volatile uint32_t last_ctx_mxcsr;
    volatile uint32_t last_ctx_fcw;
    volatile uint32_t last_ctx_ftw;
    volatile uint32_t last_ctx_xmm0_u32[4];
} shared_test_state_t;

static shared_test_state_t *g_sh = NULL;
static uint32_t g_thunk_raise_exc = 0u;
static uint32_t g_thunk_rtl_unwind = 0u;
static uint32_t g_seh_rec_slot_va = 0u;

TEST_NO_ASAN __attribute__((noinline)) static void trigger_guest_write_fault(uint32_t null_page_va, uint32_t val) {
    /* [0x00000000, 0x00010000) is PROT_NONE inside the 4 GiB guest window */
    volatile uint32_t *p = (volatile uint32_t *)DW8_PTR(null_page_va);
    *p = val;
}

TEST_NO_ASAN __attribute__((noinline)) static uint32_t trigger_guest_read_fault(uint32_t null_page_va) {
    volatile const uint32_t *p = (volatile const uint32_t *)DW8_PTR(null_page_va);
    return *p;
}

/* ---- Synthetic lifted guest functions ---- */

static void L_fault_unwind_search(CPU *c) {
    c->eax = 0x11112222u;
    c->ecx = 0x33334444u;
    c->edx = 0x55556666u;
    c->ebx = 0x77778888u;
    c->esi = 0x9999AAAAu;
    c->edi = 0xBBBBCCCCu;
    fpush(c, 3.25); /* TOP = 7, ST(0) = 3.25 */
    op_ldmxcsr(c, 0x5FC0u);
    c->xmm[0].u32[0] = 0x10203040u;
    c->xmm[0].u32[1] = 0x50607080u;
    c->xmm[0].u32[2] = 0x90A0B0C0u;
    c->xmm[0].u32[3] = 0xD0E0F001u;
    c->xmm[7].u32[0] = 0xCAFE1234u;
    c->xmm[7].u32[1] = 0x5678BEEFu;
    c->xmm[7].u32[2] = 0x0BADF00Du;
    c->xmm[7].u32[3] = 0xABCD9876u;

    c->eip = VA_FAULT_UNWIND_SEARCH;
    trigger_guest_write_fault(0x00000024u, 0xCAFEBABEu);
    g_sh->after_fault_ran++;
}

static void L_fault_rtl_unwind(CPU *c) {
    c->eip = VA_FAULT_RTL_UNWIND;
    trigger_guest_read_fault(0x0000002Cu);
    g_sh->after_fault_ran++;
}

static void L_fault_cont_exec(CPU *c) {
    op_ldmxcsr(c, 0x1F80u);
    c->xmm[0].u64[0] = 0x1111111122222222ULL;
    c->xmm[0].u64[1] = 0x3333333344444444ULL;
    c->eip = VA_FAULT_CONT_EXEC;
    (void)trigger_guest_read_fault(0x00000038u);
    /* Must NEVER execute when CONTINUE_EXECUTION redirects ctx.Eip! */
    g_sh->after_fault_ran++;
    c->eax = 0xBAD00001u;
}

static void L_sw_raise_cont_exec(CPU *c) {
    op_ldmxcsr(c, 0x1F80u);
    c->xmm[0].u32[0] = 1u;
    c->xmm[0].u32[1] = 2u;
    c->xmm[0].u32[2] = 3u;
    c->xmm[0].u32[3] = 4u;
    /* RaiseException(0xE0000042, flags=0, nargs=0, args=0) */
    push32(c, 0u);
    push32(c, 0u);
    push32(c, 0u);
    push32(c, 0xE0000042u);
    push32(c, VA_SW_RAISE_CONT_EXEC + 0x20u);
    dispatch(c, g_thunk_raise_exc);
    /* Must NEVER execute because handler redirects ctx.Eip -> VA_RESUME_TARGET! */
    g_sh->after_fault_ran++;
    c->eax = 0xBAD00002u;
}

static void L_sw_raise_unwind(CPU *c) {
    push32(c, 0u);
    push32(c, 0u);
    push32(c, DW8_EXCEPTION_NONCONTINUABLE);
    push32(c, 0xE0000099u);
    push32(c, VA_SW_RAISE_UNWIND + 0x20u);
    dispatch(c, g_thunk_raise_exc);
    g_sh->after_fault_ran++;
}

static void L_resume_target(CPU *c) {
    g_sh->resume_hits++;
    assert(c->eax == 0x13572468u);
    assert(cpu_get_mxcsr(c) == 0x3F80u);
    assert(c->xmm[0].u32[0] == 0xDEADBEEFu);
    assert(c->xmm[0].u32[1] == 0xCAFEBABEu);
    assert(c->xmm[0].u32[2] == 0x11223344u);
    assert(c->xmm[0].u32[3] == 0x55667788u);
    c->ebx = 0xA5A55A5Au;
    uint32_t ret_va = pop32(c);
    (void)ret_va;
}

static void record_context_observations(uint32_t rec_va, uint32_t ctx_va) {
    g_sh->last_exc_code    = rd32(rec_va + 0x00u);
    g_sh->last_access_type = rd32(rec_va + 0x14u);
    g_sh->last_fault_va    = rd32(rec_va + 0x18u);
    g_sh->last_ctx_flags   = rd32(ctx_va + 0x00u);
    g_sh->last_ctx_fcw     = rd32(ctx_va + 0x1Cu);
    g_sh->last_ctx_ftw     = rd32(ctx_va + 0x24u);
    g_sh->last_ctx_mxcsr   = rd32(ctx_va + 0xCCu + 0x18u);
    for (int i = 0; i < 4; ++i) {
        g_sh->last_ctx_xmm0_u32[i] = rd32(ctx_va + 0xCCu + 0xA0u + (uint32_t)(i * 4));
    }
}

/* __cdecl SEH handler: inspect full 0x2CC CONTEXT and return CONTINUE_SEARCH */
static void L_handler_inspect_search(CPU *c) {
    uint32_t rec_va = rd32(c->esp + 4u);
    uint32_t ctx_va = rd32(c->esp + 12u);
    g_sh->handler_hits++;
    record_context_observations(rec_va, ctx_va);

    /* Verify GPRs, x87 ST(0)=3.25 in FloatSave, and XMM7 in FXSAVE */
    assert(rd32(ctx_va + 0x00u) == 0x0001002Fu);
    assert(rd32(ctx_va + 0xB0u) == 0x11112222u); /* Eax */
    assert(rd32(ctx_va + 0xACu) == 0x33334444u); /* Ecx */
    assert(rd32(ctx_va + 0xA8u) == 0x55556666u); /* Edx */
    assert(rd32(ctx_va + 0xA4u) == 0x77778888u); /* Ebx */
    assert(rd32(ctx_va + 0xA0u) == 0x9999AAAAu); /* Esi */
    assert(rd32(ctx_va + 0x9Cu) == 0xBBBBCCCCu); /* Edi */
    double st0 = _dw8_rdf80(DW8_MEM_BASE_PTR, ctx_va + 0x38u);
    assert(fabs(st0 - 3.25) < 1e-12);
    assert(rd32(ctx_va + 0xCCu + 0xA0u + 7u * 16u + 0u) == 0xCAFE1234u);
    assert(rd32(ctx_va + 0xCCu + 0xA0u + 7u * 16u + 12u) == 0xABCD9876u);

    DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_SEARCH);
}

/* __cdecl SEH handler: invoke RtlUnwind(frame_va, 0, rec_va, 0x778899AA) */
static void L_handler_rtl_unwind(CPU *c) {
    uint32_t rec_va   = rd32(c->esp + 4u);
    uint32_t frame_va = rd32(c->esp + 8u);
    uint32_t ctx_va   = rd32(c->esp + 12u);
    if ((rd32(rec_va + 0x04u) & DW8_EXCEPTION_UNWINDING) != 0u) {
        DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_SEARCH);
        return;
    }
    g_sh->handler_hits++;
    record_context_observations(rec_va, ctx_va);

    push32(c, 0x778899AAu);
    push32(c, rec_va);
    push32(c, 0u);
    push32(c, frame_va);
    push32(c, 0x0EFF00E0u);
    dispatch(c, g_thunk_rtl_unwind);
    DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_SEARCH);
}

/* __cdecl SEH handler: modify ctx.Eip, ctx.Eax, FXSAVE.MXCSR, FXSAVE.XMM0 -> CONTINUE_EXECUTION */
static void L_handler_cont_exec(CPU *c) {
    uint32_t rec_va = rd32(c->esp + 4u);
    uint32_t ctx_va = rd32(c->esp + 12u);
    g_sh->handler_hits++;
    record_context_observations(rec_va, ctx_va);

    wr32(ctx_va + 0xB8u, VA_RESUME_TARGET);          /* ctx.Eip */
    wr32(ctx_va + 0xB0u, 0x13572468u);               /* ctx.Eax */
    wr32(ctx_va + 0xCCu + 0x18u, 0x3F80u);           /* FXSAVE.MXCSR (RC=DOWNWARD) */
    wr32(ctx_va + 0xCCu + 0xA0u + 0u,  0xDEADBEEFu); /* XMM0[0] */
    wr32(ctx_va + 0xCCu + 0xA0u + 4u,  0xCAFEBABEu); /* XMM0[1] */
    wr32(ctx_va + 0xCCu + 0xA0u + 8u,  0x11223344u); /* XMM0[2] */
    wr32(ctx_va + 0xCCu + 0xA0u + 12u, 0x55667788u); /* XMM0[3] */

    DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_EXECUTION);
}

/* __cdecl SEH handler: triggers recursive hardware SIGSEGV while g_tls_seh_tramp_active == 1 */
static void L_handler_recursive_segv(CPU *c) {
    (void)c;
    g_sh->handler_hits++;
    (void)trigger_guest_read_fault(0x00000044u);
    DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_SEARCH);
}

/* Unregistered handler (present in lifted table, NOT in SafeSEH table!) */
static void L_handler_unregistered(CPU *c) {
    g_sh->unreg_hits++;
    DW8_RET_CDECL(c, DW8_EXCEPTION_CONTINUE_EXECUTION);
}

const dw8_func_entry_t g_dw8_lifted_funcs[] = {
    { VA_FAULT_UNWIND_SEARCH,  L_fault_unwind_search  },
    { VA_FAULT_RTL_UNWIND,     L_fault_rtl_unwind     },
    { VA_FAULT_CONT_EXEC,      L_fault_cont_exec      },
    { VA_SW_RAISE_CONT_EXEC,   L_sw_raise_cont_exec   },
    { VA_SW_RAISE_UNWIND,      L_sw_raise_unwind      },
    { VA_RESUME_TARGET,        L_resume_target        },
    { VA_HANDLER_INSPECT_SRCH, L_handler_inspect_search },
    { VA_HANDLER_RTL_UNWIND,   L_handler_rtl_unwind   },
    { VA_HANDLER_CONT_EXEC,    L_handler_cont_exec    },
    { VA_HANDLER_RECURSIVE,    L_handler_recursive_segv },
    { VA_HANDLER_UNREGISTERED, L_handler_unregistered },
};
const uint32_t g_dw8_lifted_count =
    (uint32_t)(sizeof(g_dw8_lifted_funcs) / sizeof(g_dw8_lifted_funcs[0]));

/* ---- Filesystem helpers ---- */

static uint32_t count_files_with_prefix(const char *dir, const char *prefix, char *first_out, size_t cap) {
    DIR *d = opendir(dir);
    if (!d) return 0u;
    uint32_t cnt = 0u;
    size_t plen = strlen(prefix);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, prefix, plen) == 0) {
            if (cnt == 0u && first_out && cap > 0u) {
                snprintf(first_out, cap, "%s/%s", dir, ent->d_name);
            }
            cnt++;
        }
    }
    closedir(d);
    return cnt;
}

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(sz >= 0);
    char *buf = (char *)malloc((size_t)sz + 1u);
    assert(buf != NULL);
    size_t n = fread(buf, 1u, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static uint32_t init_guest_cpu_ex(CPU *c, uint32_t stack_top, uint32_t tib_va, uint32_t handler_va) {
    memset(c, 0, sizeof(*c));
    c->fs_base = tib_va;
    c->cs = 0x23u;
    c->ds = c->es = c->ss = 0x23u;
    c->fs = 0x3Bu;

    uint32_t rec_slot_va = stack_top - 0x40u;
    wr32(rec_slot_va + 0u, 0xFFFFFFFFu); /* Next */
    wr32(rec_slot_va + 4u, handler_va);  /* Handler */
    FS_WR32(c, 0x00u, rec_slot_va);

    c->esp = stack_top - 0x80u;
    c->ebp = c->esp;
    push32(c, 0x0EFFFFFEu); /* sentinel return address */
    return rec_slot_va;
}

static void init_guest_cpu(CPU *c, uint32_t stack_top, uint32_t tib_va, uint32_t handler_va) {
    g_seh_rec_slot_va = init_guest_cpu_ex(c, stack_top, tib_va, handler_va);
}

typedef struct {
    uint32_t worker_id;
    uint32_t stack_top;
    uint32_t tib_va;
    int      fault_unprotected;
    int      ok;
} seh_worker_arg_t;

static void seh_worker_x28_body(void *opaque) {
    seh_worker_arg_t *arg = (seh_worker_arg_t *)opaque;
    char tname[32];
    snprintf(tname, sizeof(tname), "DW8_SEHWorker_%u", arg->worker_id);
    dw8_crash_register_own_thread(tname);
    /* Idempotent double-registration check */
    dw8_crash_register_own_thread(tname);

    CPU wcpu;
    uint32_t rec_va = init_guest_cpu_ex(&wcpu, arg->stack_top, arg->tib_va, VA_HANDLER_CONT_EXEC);
    dw8_crash_set_active_cpu(&wcpu);
    assert(dw8_crash_get_active_cpu() == &wcpu);

    if (arg->fault_unprotected) {
        /* Unprotected worker fault -> must dump worker active_cpu EIP in crash_*.txt */
        dispatch(&wcpu, VA_FAULT_CONT_EXEC);
        arg->ok = 0;
    } else {
        uint32_t exc_code = 0xFFFFFFFFu;
        int rc = dw8_dispatch_seh_protected(&wcpu, VA_FAULT_CONT_EXEC, rec_va, 0u, &exc_code);
        assert(rc == 0 && exc_code == 0u);
        assert(wcpu.eax == 0x13572468u);
        assert(wcpu.ebx == 0xA5A55A5Au);
        assert(cpu_get_mxcsr(&wcpu) == 0x3F80u);
        op_ldmxcsr(&wcpu, 0x1F80u);
        arg->ok = 1;
    }
    dw8_crash_set_active_cpu(NULL);
    assert(dw8_crash_get_active_cpu() == NULL);
}

static void *seh_worker_thread_entry(void *opaque) {
    dw8_x28_trampoline(seh_worker_x28_body, opaque);
    return NULL;
}

int main(void) {
    char base_dir[] = "/tmp/dw8_seh_tramp_test_XXXXXX";
    assert(mkdtemp(base_dir) != NULL);

    char main_diag[512];
    snprintf(main_diag, sizeof(main_diag), "%s/main_diag", base_dir);
    mkdir(main_diag, 0755);

    g_sh = (shared_test_state_t *)mmap(NULL, sizeof(shared_test_state_t),
                                       PROT_READ | PROT_WRITE,
                                       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(g_sh != MAP_FAILED);
    memset((void *)g_sh, 0, sizeof(*g_sh));

    setenv("DW8_SEH_TRAMPOLINE", "1", 1);
    assert(dw8_crash_handler_init(main_diag, "m32sehtramp0001") == 0);
    dw8_crash_register_own_thread("DW8_SEHTestMain");

    assert(dw8_mem_init() == 0);
    dw8_x28_reload_base();
    dw8_crash_set_guest_mem_base(g_dw8_mem_base);

    assert(dw8_dispatch_init() == 0);
    dw8_register_all_shims();
    g_thunk_raise_exc  = dw8_lookup_proc_address("KERNEL32.dll", "RaiseException");
    g_thunk_rtl_unwind = dw8_lookup_proc_address("KERNEL32.dll", "RtlUnwind");
    assert(g_thunk_raise_exc != 0u && g_thunk_rtl_unwind != 0u);

    /* Register ONLY the 4 authorized SafeSEH handlers (excluding VA_HANDLER_UNREGISTERED!) */
    const uint32_t safe_handlers[4] = {
        VA_HANDLER_INSPECT_SRCH,
        VA_HANDLER_RTL_UNWIND,
        VA_HANDLER_CONT_EXEC,
        VA_HANDLER_RECURSIVE,
    };
    assert(dw8_seh_init_safeseh_table(safe_handlers, 4u) == 0);
    assert(dw8_seh_is_valid_handler(VA_HANDLER_INSPECT_SRCH) == 1);
    assert(dw8_seh_is_valid_handler(VA_HANDLER_UNREGISTERED) == 0);

    uint32_t stack_bot = 0u;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bot);
    uint32_t tib_va    = dw8_tib_alloc(1001u, stack_top, stack_bot);
    assert(stack_top != 0u && tib_va != 0u);

    /* =========================================================================
     * 1. Protected hardware SIGSEGV -> 0x2CC CONTEXT + EXECUTE_HANDLER & RtlUnwind
     * ========================================================================= */
    {
        CPU cpu;
        memset((void *)g_sh, 0, sizeof(*g_sh));
        init_guest_cpu(&cpu, stack_top, tib_va, VA_HANDLER_INSPECT_SRCH);
        dw8_crash_set_active_cpu(&cpu);

        uint32_t exc_code = 0u;
        int rc = dw8_dispatch_seh_protected(&cpu, VA_FAULT_UNWIND_SEARCH, 0xFFFFFFFFu, 0u, &exc_code);
        assert(rc == 1);
        assert(exc_code == 0xC0000005u);
        assert(g_sh->handler_hits == 1u);
        assert(g_sh->after_fault_ran == 0u);
        assert(g_sh->last_exc_code == 0xC0000005u);
        assert(g_sh->last_fault_va == 0x00000024u);
        assert(g_sh->last_ctx_flags == 0x0001002Fu);
        assert(g_sh->last_ctx_fcw == 0x027Fu);
        assert(g_sh->last_ctx_mxcsr == 0x5FC0u);
        assert(g_sh->last_ctx_xmm0_u32[0] == 0x10203040u);
        assert(g_sh->last_ctx_xmm0_u32[3] == 0xD0E0F001u);
        assert(FS_RD32(&cpu, 0x00u) == 0xFFFFFFFFu);
        assert(dw8_crash_is_seh_tramp_active() == 0);
        assert(dw8_crash_get_seh_frame_top() == NULL);
        assert(count_files_with_prefix(main_diag, "crash_", NULL, 0u) == 0u);

        /* Subtest 1B: RtlUnwind from hardware SIGSEGV recovery stub */
        memset((void *)g_sh, 0, sizeof(*g_sh));
        init_guest_cpu(&cpu, stack_top, tib_va, VA_HANDLER_RTL_UNWIND);
        exc_code = 0u;
        rc = dw8_dispatch_seh_protected(&cpu, VA_FAULT_RTL_UNWIND, g_seh_rec_slot_va, 0u, &exc_code);
        assert(rc == 2);
        assert(cpu.eax == 0x778899AAu);
        assert(exc_code == 0xC0000005u);
        assert(g_sh->handler_hits == 1u);
        assert(g_sh->after_fault_ran == 0u);
        assert(g_sh->last_fault_va == 0x0000002Cu);
        assert(dw8_crash_is_seh_tramp_active() == 0);
        assert(count_files_with_prefix(main_diag, "crash_", NULL, 0u) == 0u);
        dw8_crash_set_active_cpu(NULL);
        printf("[PASS] 1/5 Protected SIGSEGV -> 0x2CC CONTEXT (GPR/x87/XMM/MXCSR) + EXECUTE_HANDLER & RtlUnwind\n");
    }

    /* =========================================================================
     * 2. CONTINUE_EXECUTION modifying ctx.Eip + GPR + XMM + MXCSR (HW & SW)
     * ========================================================================= */
    {
        CPU cpu;
        /* Two consecutive hardware SIGSEGVs on the same thread -> CONTINUE_EXECUTION */
        for (int iter = 0; iter < 2; ++iter) {
            memset((void *)g_sh, 0, sizeof(*g_sh));
            init_guest_cpu(&cpu, stack_top, tib_va, VA_HANDLER_CONT_EXEC);
            dw8_crash_set_active_cpu(&cpu);

            uint32_t exc_code = 0xFFFFFFFFu;
            int rc = dw8_dispatch_seh_protected(&cpu, VA_FAULT_CONT_EXEC, g_seh_rec_slot_va, 0u, &exc_code);
            assert(rc == 0);
            assert(exc_code == 0u);
            assert(g_sh->handler_hits == 1u);
            assert(g_sh->resume_hits == 1u);
            assert(g_sh->after_fault_ran == 0u);
            assert(g_sh->last_fault_va == 0x00000038u);
            assert(cpu.eax == 0x13572468u);
            assert(cpu.ebx == 0xA5A55A5Au);
            assert(cpu_get_mxcsr(&cpu) == 0x3F80u);
            assert(cpu.xmm[0].u32[0] == 0xDEADBEEFu);
            assert(cpu.xmm[0].u32[3] == 0x55667788u);
            assert(dw8_crash_is_seh_tramp_active() == 0);
            assert(count_files_with_prefix(main_diag, "crash_", NULL, 0u) == 0u);
        }

        /* Software RaiseException -> CONTINUE_EXECUTION modifying ctx.Eip, XMM0, MXCSR */
        memset((void *)g_sh, 0, sizeof(*g_sh));
        init_guest_cpu(&cpu, stack_top, tib_va, VA_HANDLER_CONT_EXEC);
        dw8_crash_set_active_cpu(&cpu);
        uint32_t exc_code = 0xFFFFFFFFu;
        int rc = dw8_dispatch_seh_protected(&cpu, VA_SW_RAISE_CONT_EXEC, g_seh_rec_slot_va, 0u, &exc_code);
        assert(rc == 0);
        assert(exc_code == 0u);
        assert(g_sh->handler_hits == 1u);
        assert(g_sh->resume_hits == 1u);
        assert(g_sh->after_fault_ran == 0u);
        assert(g_sh->last_exc_code == 0xE0000042u);
        assert(g_sh->last_ctx_flags == 0x0001002Fu);
        assert(cpu.eax == 0x13572468u);
        assert(cpu.ebx == 0xA5A55A5Au);
        assert(cpu_get_mxcsr(&cpu) == 0x3F80u);
        dw8_crash_set_active_cpu(NULL);
        op_ldmxcsr(&cpu, 0x1F80u);
        printf("[PASS] 2/5 Protected SIGSEGV (x2) & RaiseException -> CONTINUE_EXECUTION new ctx.Eip/XMM/MXCSR\n");
    }

    /* =========================================================================
     * 3. DW8_SEH_TRAMPOLINE=0 kill-switch (SW RaiseException still works, HW dumps)
     * ========================================================================= */
    {
        char ks_diag[512];
        snprintf(ks_diag, sizeof(ks_diag), "%s/killswitch_diag", base_dir);
        mkdir(ks_diag, 0755);

        setenv("DW8_SEH_TRAMPOLINE", "0", 1);
        dw8_crash_reload_seh_trampoline_env();

        /* Software RaiseException unwind must remain functional under DW8_SEH_TRAMPOLINE=0 */
        CPU cpu;
        memset((void *)g_sh, 0, sizeof(*g_sh));
        init_guest_cpu(&cpu, stack_top, tib_va, VA_HANDLER_RTL_UNWIND);
        dw8_crash_set_active_cpu(&cpu);
        uint32_t exc_code = 0u;
        int rc = dw8_dispatch_seh_protected(&cpu, VA_SW_RAISE_UNWIND, g_seh_rec_slot_va, 0u, &exc_code);
        assert(rc == 2);
        assert(cpu.eax == 0x778899AAu);
        assert(g_sh->handler_hits == 1u);
        dw8_crash_set_active_cpu(NULL);

        /* Hardware SIGSEGV under DW8_SEH_TRAMPOLINE=0 must NOT trampoline -> writes crash_*.txt */
        memset((void *)g_sh, 0, sizeof(*g_sh));
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            dw8_crash_handler_shutdown();
            assert(dw8_crash_handler_init(ks_diag, "m32killswitch") == 0);
            dw8_crash_register_own_thread("DW8_KSChild");
            dw8_x28_reload_base();
            dw8_crash_set_guest_mem_base(g_dw8_mem_base);

            CPU c_ch;
            init_guest_cpu(&c_ch, stack_top, tib_va, VA_HANDLER_CONT_EXEC);
            dw8_crash_set_active_cpu(&c_ch);
            uint32_t ec = 0u;
            (void)dw8_dispatch_seh_protected(&c_ch, VA_FAULT_CONT_EXEC, g_seh_rec_slot_va, 0u, &ec);
            _exit(0);
        }
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
        assert(g_sh->handler_hits == 0u);
        char dump_p[600] = "";
        assert(count_files_with_prefix(ks_diag, "crash_", dump_p, sizeof(dump_p)) == 1u);
        char *txt = read_text_file(dump_p);
        assert(txt && strstr(txt, "dw8_dump_kind=crash") != NULL);
        assert(strstr(txt, "si_in_guest=1") != NULL);
        free(txt);

        setenv("DW8_SEH_TRAMPOLINE", "1", 1);
        dw8_crash_reload_seh_trampoline_env();
        printf("[PASS] 3/5 DW8_SEH_TRAMPOLINE=0 kill-switch (SW RaiseException works, HW SIGSEGV dumps cleanly)\n");
    }

    /* =========================================================================
     * 4. Double-Blind Fault Injections (3 child subprocesses -> untouched dumps)
     * ========================================================================= */
    {
        /* (4a) Unprotected crash: g_tls_seh_top == NULL (active_cpu != NULL & valid FS:[0]) */
        {
            char d_unprot[512];
            snprintf(d_unprot, sizeof(d_unprot), "%s/fi_unprotected", base_dir);
            mkdir(d_unprot, 0755);
            memset((void *)g_sh, 0, sizeof(*g_sh));

            pid_t pid = fork();
            assert(pid >= 0);
            if (pid == 0) {
                dw8_crash_handler_shutdown();
                assert(dw8_crash_handler_init(d_unprot, "m32fi_unprot") == 0);
                dw8_crash_register_own_thread("DW8_FI_Unprot");
                dw8_x28_reload_base();
                dw8_crash_set_guest_mem_base(g_dw8_mem_base);

                CPU c_ch;
                init_guest_cpu(&c_ch, stack_top, tib_va, VA_HANDLER_CONT_EXEC);
                dw8_crash_set_active_cpu(&c_ch);
                assert(dw8_crash_get_seh_frame_top() == NULL);
                /* Plain unprotected dispatch(): g_tls_seh_top MUST remain NULL! */
                dispatch(&c_ch, VA_FAULT_CONT_EXEC);
                _exit(0);
            }
            int status = 0;
            assert(waitpid(pid, &status, 0) == pid);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
            assert(g_sh->handler_hits == 0u);
            char dump_p[600] = "";
            assert(count_files_with_prefix(d_unprot, "crash_", dump_p, sizeof(dump_p)) == 1u);
            char *txt = read_text_file(dump_p);
            assert(txt != NULL);
            assert(strstr(txt, "dw8_dump_kind=crash") != NULL);
            assert(strstr(txt, "si_in_guest=1") != NULL);
            assert(strstr(txt, "eip=0x00401120") != NULL);
            free(txt);
        }

        /* (4b) Non-SafeSEH handler in FS:[0] inside protected dw8_seh_frame_t */
        {
            char d_nonsafe[512];
            snprintf(d_nonsafe, sizeof(d_nonsafe), "%s/fi_nonsafeseh", base_dir);
            mkdir(d_nonsafe, 0755);
            memset((void *)g_sh, 0, sizeof(*g_sh));

            pid_t pid = fork();
            assert(pid >= 0);
            if (pid == 0) {
                dw8_crash_handler_shutdown();
                assert(dw8_crash_handler_init(d_nonsafe, "m32fi_nonsafe") == 0);
                dw8_crash_register_own_thread("DW8_FI_NonSafe");
                dw8_x28_reload_base();
                dw8_crash_set_guest_mem_base(g_dw8_mem_base);

                CPU c_ch;
                init_guest_cpu(&c_ch, stack_top, tib_va, VA_HANDLER_UNREGISTERED);
                dw8_crash_set_active_cpu(&c_ch);
                uint32_t ec = 0u;
                (void)dw8_dispatch_seh_protected(&c_ch, VA_FAULT_CONT_EXEC, g_seh_rec_slot_va, 0u, &ec);
                _exit(0);
            }
            int status = 0;
            assert(waitpid(pid, &status, 0) == pid);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
            assert(g_sh->unreg_hits == 0u);
            char dump_p[600] = "";
            assert(count_files_with_prefix(d_nonsafe, "crash_", dump_p, sizeof(dump_p)) == 1u);
            char *txt = read_text_file(dump_p);
            assert(txt != NULL);
            assert(strstr(txt, "dw8_dump_kind=crash") != NULL);
            assert(strstr(txt, "si_in_guest=1") != NULL);
            free(txt);
        }

        /* (4c) Recursive SIGSEGV inside recovery stub / SEH handler */
        {
            char d_rec[512];
            snprintf(d_rec, sizeof(d_rec), "%s/fi_recursive", base_dir);
            mkdir(d_rec, 0755);
            memset((void *)g_sh, 0, sizeof(*g_sh));

            pid_t pid = fork();
            assert(pid >= 0);
            if (pid == 0) {
                dw8_crash_handler_shutdown();
                assert(dw8_crash_handler_init(d_rec, "m32fi_recursive") == 0);
                dw8_crash_register_own_thread("DW8_FI_Recursive");
                dw8_x28_reload_base();
                dw8_crash_set_guest_mem_base(g_dw8_mem_base);

                CPU c_ch;
                init_guest_cpu(&c_ch, stack_top, tib_va, VA_HANDLER_RECURSIVE);
                dw8_crash_set_active_cpu(&c_ch);
                uint32_t ec = 0u;
                (void)dw8_dispatch_seh_protected(&c_ch, VA_FAULT_CONT_EXEC, g_seh_rec_slot_va, 0u, &ec);
                _exit(0);
            }
            int status = 0;
            assert(waitpid(pid, &status, 0) == pid);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
            /* First SIGSEGV entered recovery stub once; recursive SIGSEGV stayed in fatal handler! */
            assert(g_sh->handler_hits == 1u);
            char dump_p[600] = "";
            assert(count_files_with_prefix(d_rec, "crash_", dump_p, sizeof(dump_p)) == 1u);
            char *txt = read_text_file(dump_p);
            assert(txt != NULL);
            assert(strstr(txt, "dw8_dump_kind=crash") != NULL);
            assert(strstr(txt, "si_in_guest=1") != NULL);
            free(txt);
        }
        printf("[PASS] 4/5 Double-blind fault injections (unprotected / non-SafeSEH / recursive SIGSEGV -> untouched dumps)\n");
    }

    /* =========================================================================
     * 5. Worker pthread active_cpu + sigaltstack lifecycle & worker crash dump
     * ========================================================================= */
    {
        uint32_t w_bot[2] = {0u, 0u};
        uint32_t w_top[2] = {0u, 0u};
        uint32_t w_tib[2] = {0u, 0u};
        seh_worker_arg_t w_args[2];
        pthread_t w_tids[2];

        for (uint32_t i = 0u; i < 2u; ++i) {
            w_top[i] = dw8_stack_alloc(DW8_MIN_THREAD_STACK_SIZE, &w_bot[i]);
            w_tib[i] = dw8_tib_alloc(2000u + i, w_top[i], w_bot[i]);
            assert(w_top[i] != 0u && w_tib[i] != 0u);
            memset(&w_args[i], 0, sizeof(w_args[i]));
            w_args[i].worker_id = i;
            w_args[i].stack_top = w_top[i];
            w_args[i].tib_va    = w_tib[i];
            w_args[i].fault_unprotected = 0;
        }

        memset((void *)g_sh, 0, sizeof(*g_sh));
        for (uint32_t i = 0u; i < 2u; ++i) {
            assert(pthread_create(&w_tids[i], NULL, seh_worker_thread_entry, &w_args[i]) == 0);
        }
        for (uint32_t i = 0u; i < 2u; ++i) {
            assert(pthread_join(w_tids[i], NULL) == 0);
            assert(w_args[i].ok == 1);
        }
        assert(count_files_with_prefix(main_diag, "crash_", NULL, 0u) == 0u);

        /* Child subprocess: unprotected crash on spawned worker thread captures worker active_cpu EIP */
        char d_worker[512];
        snprintf(d_worker, sizeof(d_worker), "%s/fi_worker_thread", base_dir);
        mkdir(d_worker, 0755);
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            dw8_crash_handler_shutdown();
            assert(dw8_crash_handler_init(d_worker, "m32fi_worker") == 0);
            dw8_crash_register_own_thread("DW8_MainIdle");
            dw8_x28_reload_base();
            dw8_crash_set_guest_mem_base(g_dw8_mem_base);

            seh_worker_arg_t warg;
            memset(&warg, 0, sizeof(warg));
            warg.worker_id = 7u;
            warg.stack_top = w_top[0];
            warg.tib_va    = w_tib[0];
            warg.fault_unprotected = 1;
            pthread_t wt;
            assert(pthread_create(&wt, NULL, seh_worker_thread_entry, &warg) == 0);
            pthread_join(wt, NULL);
            _exit(0);
        }
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
        char dump_p[600] = "";
        assert(count_files_with_prefix(d_worker, "crash_", dump_p, sizeof(dump_p)) == 1u);
        char *txt = read_text_file(dump_p);
        assert(txt != NULL);
        assert(strstr(txt, "dw8_dump_kind=crash") != NULL);
        assert(strstr(txt, "DW8_SEHWorker_7") != NULL);
        assert(strstr(txt, "eip=0x00401120") != NULL);
        free(txt);
        printf("[PASS] 5/5 Worker pthread active_cpu + sigaltstack destructor & worker crash dump\n");
    }

    dw8_dispatch_shutdown();
    dw8_crash_handler_shutdown();
    dw8_mem_shutdown();
    munmap((void *)g_sh, sizeof(*g_sh));
    printf("=== ALL host_seh_trampoline_test CHECKS PASSED ===\n");
    return 0;
}
