/*
 * runtime/core/cpu_fpu_ext.h
 *
 * Extended x87 FPU, BCD, and indirect-jump helpers for dw8-recomp lifted C
 * translation units. Kept separate from runtime/core/cpu.h so lifted chunks
 * can evolve independently of the shared core CPU header.
 */
#ifndef DW8_RECOMP_CPU_FPU_EXT_H
#define DW8_RECOMP_CPU_FPU_EXT_H

#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x87 FXAM: examine ST(0) and update FPU status word condition codes:
 *   C3 = bit 14 (0x4000)
 *   C2 = bit 10 (0x0400)
 *   C1 = bit  9 (0x0200) -> sign bit of ST(0)
 *   C0 = bit  8 (0x0100)
 *
 * Used by MSVC CRT _trandisp1 (0x005BEEF0) and _trandisp2 (0x005BEF57)
 * together with fnstsw + xlatb (table at 0x009E431C).
 */
static inline void op_fxam(CPU * __restrict c) {
    double v = *fst(c, 0);
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if (signbit(v)) {
        sw |= 0x0200u; /* C1 = sign */
    }
    switch (fpclassify(v)) {
        case FP_NAN:       sw |= 0x0100u; break; /* C3=0, C2=0, C0=1 */
        case FP_INFINITE:  sw |= 0x0500u; break; /* C3=0, C2=1, C0=1 */
        case FP_ZERO:      sw |= 0x4000u; break; /* C3=1, C2=0, C0=0 */
        case FP_SUBNORMAL: sw |= 0x4400u; break; /* C3=1, C2=1, C0=0 */
        default:           sw |= 0x0400u; break; /* FP_NORMAL: C3=0, C2=1, C0=0 */
    }
    c->fpu_sw = sw;
}

/*
 * x86 AAA: ASCII adjust AL after addition.
 * Appears once at 0x005B1ED4 (unreachable embedded jump-table dword 0x005B1F37
 * inside MSVC CRT memcpy), implemented faithfully for architectural completeness.
 */
static inline void op_aaa(CPU * __restrict c) {
    uint8_t al = R8L(c->eax);
    if ((al & 0x0Fu) > 9u || c->af) {
        SET16(c->eax, (uint16_t)(R16(c->eax) + 0x0106u));
        c->af = 1u;
        c->cf = 1u;
    } else {
        c->af = 0u;
        c->cf = 0u;
    }
    SET8L(c->eax, R8L(c->eax) & 0x0Fu);
}

/*
 * Indirect / tail-jump dispatcher bridge.
 * pcrecomp lift32_cpu.py emits dispatch_jmp(c, target) for indirect jmps
 * (switch fallbacks, IAT jump thunks, CRT _trandisp jumps). In the flat CPU
 * model, tail jumps share the same dispatcher entry point as calls.
 */
#ifndef dispatch_jmp
static inline void dispatch_jmp(CPU *c, uint32_t target_va) {
    dispatch(c, target_va);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_CPU_FPU_EXT_H */
