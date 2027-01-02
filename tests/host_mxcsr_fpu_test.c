/*
 * tests/host_mxcsr_fpu_test.c
 *
 * Host & ARM64 verification suite for Phase C M3.1 (WP-C1a):
 *  1. Compile-time ABI lock (`dw8_abi.h` _Static_asserts matching `dw8_cpu_view_t`
 *     prefix `eax..fs_base`, `DW8_OFF_MXCSR_XOR`, and 16-byte `CPU::xmm` alignment).
 *  2. `CPU::mxcsr_xor` zero-initialization invariant (`memset(0)` -> `0x1F80u`),
 *     reserved-bit `[31:16]` masking, and `ldmxcsr` / `stmxcsr` guest memory round-trip.
 *  3. Host rounding-control (`RC` -> `FE_TONEAREST`/`FE_DOWNWARD`/`FE_UPWARD`/`FE_TOWARDZERO`)
 *     + `FTZ`/`DAZ` hardware sync (`MXCSR` / `FPCR.FZ`), host trap-mask safety (no SIGFPE
 *     when guest unmasks `0x1F80u`), and `DW8_MXCSR_SYNC_HOST=0` runtime kill-switch.
 *  4. x87 `fnsave` / `frstor` genuine 16-bit `FTW` physical-slot classification +
 *     `g_dw8_x87_ext[8]` / `g_dw8_x87_shadow_bits[8]` consistency in BOTH fast
 *     (`DW8_X87_STRICT=0`) and strict (`DW8_X87_STRICT=1`, 64-bit x87 mantissa round-trip
 *     & zero stale shadow revival) modes (`NEW-C06`).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <fenv.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../runtime/core/cpu.h"
#include "../runtime/core/cpu_fpu_ext.h"
#include "../runtime/core/dw8_abi.h"

/* Stub runtime globals so this unit test links standalone with -lm */
static DW8_ALIGN16 uint8_t g_test_guest_mem[65536];
uint8_t *g_dw8_mem_base = g_test_guest_mem;
uint32_t g_image_delta = 0u;
uint32_t g_dw8_force_orig = 0u;

void dispatch(CPU *c, uint32_t target_va) {
    (void)c;
    (void)target_va;
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    dispatch(c, target_va);
}

void dw8_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "unexpected RECOMP_TODO at 0x%08X: %s\n", va, text ? text : "");
    abort();
}

static int host_ftz_daz_active(void) {
#if defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return ((fpcr >> 24) & 1ULL) != 0ULL;
#elif defined(__x86_64__) || defined(__i386__)
    uint32_t hmx = 0;
    __asm__ volatile("stmxcsr %0" : "=m"(hmx));
    return (hmx & DW8_MXCSR_FTZ_DAZ) == DW8_MXCSR_FTZ_DAZ;
#else
    return 0;
#endif
}

static void test_mxcsr_zero_init_and_roundtrip(void) {
    CPU c;
    memset(&c, 0, sizeof(c));

    assert(DW8_OFF_MXCSR_XOR == offsetof(CPU, mxcsr_xor));
    assert((DW8_OFF_XMM & 15u) == 0u);
    assert(c.mxcsr_xor == 0u);
    assert(cpu_get_mxcsr(&c) == 0x1F80u);
    assert(op_stmxcsr(&c) == 0x1F80u);

    /* Reserved upper 16 bits must be masked out cleanly */
    cpu_set_mxcsr(&c, 0xDEAD1F80u);
    assert(c.mxcsr_xor == 0u);
    assert(cpu_get_mxcsr(&c) == 0x1F80u);

    /* Guest memory round-trip via wr32 / rd32 */
    const uint32_t slot_va = 0x100u;
    wr32(slot_va, op_stmxcsr(&c));
    assert(rd32(slot_va) == 0x1F80u);

    wr32(slot_va, 0xBEEF7FC5u);
    op_ldmxcsr(&c, rd32(slot_va));
    assert(op_stmxcsr(&c) == 0x7FC5u);
    assert(c.mxcsr_xor == (0x7FC5u ^ 0x1F80u));

    /* Restore default */
    op_ldmxcsr(&c, 0x1F80u);
    assert(c.mxcsr_xor == 0u);
    assert(op_stmxcsr(&c) == 0x1F80u);
    printf("[PASS] mxcsr_xor zero-init (0x1F80u), reserved-bit mask & memory round-trip\n");
}

static void test_mxcsr_rc_ftz_and_kill_switch(void) {
    unsetenv("DW8_MXCSR_SYNC_HOST");

    CPU c;
    memset(&c, 0, sizeof(c));

    volatile float one = 1.0f;
    volatile float tiny = 1.0e-20f;
    volatile float neg_one = -1.0f;

    /* RC = 00 (0x1F80): Round to Nearest */
    op_ldmxcsr(&c, 0x1F80u);
    assert(fegetround() == FE_TONEAREST);
    assert((one + tiny) == 1.0f);
    assert((neg_one - tiny) == -1.0f);
    assert(!host_ftz_daz_active());

    /* RC = 01 (0x3F80): Round Down (-inf) */
    op_ldmxcsr(&c, 0x3F80u);
    assert(op_stmxcsr(&c) == 0x3F80u);
    assert(fegetround() == FE_DOWNWARD);
    assert((one + tiny) == 1.0f);
    assert((neg_one - tiny) < -1.0f);

    /* RC = 10 (0x5F80): Round Up (+inf) */
    op_ldmxcsr(&c, 0x5F80u);
    assert(op_stmxcsr(&c) == 0x5F80u);
    assert(fegetround() == FE_UPWARD);
    assert((one + tiny) > 1.0f);
    assert((neg_one - tiny) == -1.0f);

    /* RC = 11 (0x7F80): Round Toward Zero */
    op_ldmxcsr(&c, 0x7F80u);
    assert(op_stmxcsr(&c) == 0x7F80u);
    assert(fegetround() == FE_TOWARDZERO);
    assert((one + tiny) == 1.0f);
    assert((neg_one - tiny) == -1.0f);

    /* FTZ | DAZ (0x8040) with guest exception masks cleared (0x0000):
     * Guest readback must preserve unmasked 0x8040u, while host FP traps stay masked (no SIGFPE). */
    op_ldmxcsr(&c, 0x8040u);
    assert(op_stmxcsr(&c) == 0x8040u);
    assert(fegetround() == FE_TONEAREST);
    assert(host_ftz_daz_active());
    volatile float z = 0.0f;
    volatile float inf_v = one / z;
    assert(isinf(inf_v));

    /* Reset host back to default 0x1F80u */
    op_ldmxcsr(&c, 0x1F80u);
    assert(fegetround() == FE_TONEAREST);
    assert(!host_ftz_daz_active());

    /* Test DW8_MXCSR_SYNC_HOST=0 kill-switch: guest mxcsr_xor updates, host state untouched */
    assert(setenv("DW8_MXCSR_SYNC_HOST", "0", 1) == 0);
    op_ldmxcsr(&c, 0xDFC0u); /* RC=10 (UPWARD) + FTZ + DAZ */
    assert(op_stmxcsr(&c) == 0xDFC0u);
    assert(fegetround() == FE_TONEAREST);
    assert(!host_ftz_daz_active());
    assert((one + tiny) == 1.0f);

    /* Re-enable host sync */
    assert(setenv("DW8_MXCSR_SYNC_HOST", "1", 1) == 0);
    op_ldmxcsr(&c, 0x5F80u);
    assert(fegetround() == FE_UPWARD);
    op_ldmxcsr(&c, 0x1F80u);
    assert(fegetround() == FE_TONEAREST);
    unsetenv("DW8_MXCSR_SYNC_HOST");

    printf("[PASS] ldmxcsr/stmxcsr RC + FTZ/DAZ host sync & DW8_MXCSR_SYNC_HOST=0 kill-switch\n");
}

static void run_fnsave_frstor_fast_child(void) {
    assert(dw8_x87_is_strict() == 0);

    CPU c;
    memset(&c, 0, sizeof(c));
    memset(g_test_guest_mem, 0xCC, sizeof(g_test_guest_mem));

    /* Non-zero TOP=3 to exercise physical-vs-logical slot indexing in FTW & ST(i) */
    c.fpu_top = 3;
    c.fpu_sw = (3u << 11) | 0x0100u; /* TOP=3, C0=1 */
    cpu_set_fcw(&c, 0x067Fu);        /* RC=1 (down) */

    /* Physical slot assignment:
     * phys 3 = ST(0):  3.25        -> Valid   (00 = 0)
     * phys 4 = ST(1):  0.0         -> Zero    (01 = 1)
     * phys 5 = ST(2): -0.0         -> Zero    (01 = 1)
     * phys 6 = ST(3):  NAN         -> Special (10 = 2)
     * phys 7 = ST(4):  INFINITY    -> Special (10 = 2)
     * phys 0 = ST(5): -INFINITY    -> Special (10 = 2)
     * phys 1 = ST(6):  1.0e-310    -> Special (10 = 2, double subnormal)
     * phys 2 = ST(7): -42.5        -> Valid   (00 = 0)
     */
    c.st[3] =  3.25;
    c.st[4] =  0.0;
    c.st[5] = -0.0;
    c.st[6] =  (double)NAN;
    c.st[7] =  (double)INFINITY;
    c.st[0] = -(double)INFINITY;
    c.st[1] =  1.0e-310;
    c.st[2] = -42.5;

    const uint32_t expected_tags[8] = {
        2u, /* phys 0: -Inf */
        2u, /* phys 1: subnormal */
        0u, /* phys 2: -42.5 */
        0u, /* phys 3: 3.25 */
        1u, /* phys 4: +0.0 */
        1u, /* phys 5: -0.0 */
        2u, /* phys 6: NaN */
        2u, /* phys 7: +Inf */
    };
    uint32_t expected_ftw = 0u;
    for (int p = 0; p < 8; ++p) {
        expected_ftw |= (expected_tags[p] << (2 * p));
    }

    /* Pre-poison embedded shadow stack on phys 3 with 3.25 + 2^-60 (same double bits as 3.25!) */
    const dw8_fpu_ext_t delta_2m60 = (dw8_fpu_ext_t)1.0 / (dw8_fpu_ext_t)(1ULL << 60);
    c.fpu_ext[3] = (dw8_fpu_ext_t)3.25 + delta_2m60;
    memcpy(&c.fpu_shadow_bits[3], &c.st[3], sizeof(double));
    assert(dw8_x87_get_ext(&c, 0) != (dw8_fpu_ext_t)3.25);

    const uint32_t save_va = 0x400u;
    op_fnsave(&c, save_va);

    /* Verify FNINIT reset + shadow invalidation */
    assert(cpu_get_fcw(&c) == 0x027Fu);
    assert(c.fpu_sw == 0u);
    assert(c.fpu_top == 0);
    assert(dw8_x87_get_ext(&c, 3) == (dw8_fpu_ext_t)3.25); /* shadow invalidated -> falls back to c.st[3] */

    /* Verify saved header words including genuine 16-bit FTW */
    assert(rd16(save_va + 0u) == 0x067Fu);
    assert(rd16(save_va + 4u) == ((3u << 11) | 0x0100u));
    uint32_t got_ftw = rd32(save_va + 8u);
    assert(got_ftw != 0u);
    assert(got_ftw == expected_ftw);

    /* Re-poison embedded shadow stack on c2 before frstor to prove frstor overwrites stale shadow via dw8_x87_set_ext */
    double d325 = 3.25;
    CPU c2;
    memset(&c2, 0, sizeof(c2));
    c2.fpu_ext[3] = (dw8_fpu_ext_t)3.25 + delta_2m60;
    memcpy(&c2.fpu_shadow_bits[3], &d325, sizeof(double));
    op_frstor(&c2, save_va);

    assert(cpu_get_fcw(&c2) == 0x067Fu);
    assert(c2.fpu_top == 3);
    assert((c2.fpu_sw & 0xFFFFu) == ((3u << 11) | 0x0100u));
    assert(c2.st[3] == 3.25);
    assert(c2.st[4] == 0.0 && !signbit(c2.st[4]));
    assert(c2.st[5] == 0.0 && signbit(c2.st[5]));
    assert(isnan(c2.st[6]));
    assert(isinf(c2.st[7]) && c2.st[7] > 0.0);
    assert(isinf(c2.st[0]) && c2.st[0] < 0.0);
    assert(fabs(c2.st[1] - 1.0e-310) < 1.0e-320);
    assert(c2.st[2] == -42.5);
    /* Must NOT revive stale +2^-60 shadow! */
    assert(dw8_x87_get_ext(&c2, 0) == (dw8_fpu_ext_t)3.25);
}

static void run_fnsave_frstor_strict_child(void) {
    assert(dw8_x87_is_strict() == 1);

    CPU c;
    memset(&c, 0, sizeof(c));
    memset(g_test_guest_mem, 0, sizeof(g_test_guest_mem));
    dw8_x87_invalidate_shadow(&c);

    /* Initialize all 8 slots to explicit 0.0 in strict shadow, then set TOP=6 and populate */
    for (int i = 0; i < 8; ++i) {
        dw8_x87_set_ext(&c, i, (dw8_fpu_ext_t)0.0);
    }

    /* 1 + 2^-60 requires 61 significand bits: fits exactly in x87 80-bit (64-bit mantissa)
     * and binary128 (113-bit mantissa), but rounds to 1.0 in 53-bit IEEE-754 double! */
    const dw8_fpu_ext_t delta_2m60 = (dw8_fpu_ext_t)1.0 / (dw8_fpu_ext_t)(1ULL << 60);
    const dw8_fpu_ext_t precise_val = (dw8_fpu_ext_t)1.0 + delta_2m60;
    assert((double)precise_val == 1.0);
    assert((precise_val - (dw8_fpu_ext_t)1.0) == delta_2m60);

    fpush_strict(&c, -(dw8_fpu_ext_t)INFINITY); /* phys 7 */
    fpush_strict(&c, (dw8_fpu_ext_t)NAN);       /* phys 6 */
    fpush_strict(&c, precise_val);              /* phys 5 = ST(0), TOP=5 */
    assert(c.fpu_top == 5);

    const uint32_t save_va = 0x800u;
    op_fnsave(&c, save_va);

    /* Check FTW: phys 0..4 = Zero (01), phys 5 = Valid (00), phys 6 = Special (10), phys 7 = Special (10) */
    uint32_t expected_ftw =
        (1u << 0) | (1u << 2) | (1u << 4) | (1u << 6) | (1u << 8) |
        (0u << 10) | (2u << 12) | (2u << 14);
    uint32_t got_ftw = rd32(save_va + 8u);
    assert(got_ftw == expected_ftw);

    /* After fnsave, shadow bits on phys 5 are invalidated (must NOT revive precise_val from c.st[5]==1.0) */
    assert(c.st[5] == 1.0);
    assert(dw8_x87_get_ext(&c, 5) == (dw8_fpu_ext_t)1.0);

    /* Poison embedded shadow stack on c2 with wrong values, then frstor */
    CPU c2;
    memset(&c2, 0, sizeof(c2));
    for (int p = 0; p < 8; ++p) {
        c2.fpu_ext[p] = (dw8_fpu_ext_t)999.0;
        c2.fpu_shadow_bits[p] = 0ULL;
    }
    op_frstor(&c2, save_va);

    assert(c2.fpu_top == 5);
    dw8_fpu_ext_t restored_st0 = dw8_x87_get_ext(&c2, 0);
    assert((restored_st0 - (dw8_fpu_ext_t)1.0) == delta_2m60);
    assert(isnan((double)dw8_x87_get_ext(&c2, 1)));
    assert(isinf((double)dw8_x87_get_ext(&c2, 2)) && (double)dw8_x87_get_ext(&c2, 2) < 0.0);
    assert(dw8_x87_get_ext(&c2, 3) == (dw8_fpu_ext_t)0.0);
}

static void run_in_forked_mode(const char *strict_env, void (*fn)(void), const char *label) {
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        if (strict_env) {
            setenv("DW8_X87_STRICT", strict_env, 1);
        } else {
            unsetenv("DW8_X87_STRICT");
        }
        fn();
        _exit(0);
    }
    int status = 0;
    pid_t w = waitpid(pid, &status, 0);
    assert(w == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "[FAIL] %s child failed (status=0x%x)\n", label, status);
        exit(1);
    }
    printf("[PASS] %s\n", label);
}

int main(void) {
    test_mxcsr_zero_init_and_roundtrip();
    test_mxcsr_rc_ftz_and_kill_switch();
    run_in_forked_mode("0", run_fnsave_frstor_fast_child,
                       "x87 fnsave/frstor FTW + shadow invalidation/sync (fast mode DW8_X87_STRICT=0)");
    run_in_forked_mode("1", run_fnsave_frstor_strict_child,
                       "x87 fnsave/frstor FTW + 64-bit mantissa & shadow sync (strict mode DW8_X87_STRICT=1)");
    printf("=== ALL host_mxcsr_fpu_test CHECKS PASSED ===\n");
    return 0;
}
