/*
 * runtime/core/cpu_fpu_ext.h
 *
 * Extended x87 FPU, BCD, Fast/Strict dual-mode (__float128 / 128-bit long double),
 * and indirect-jump helpers for dw8-recomp lifted C translation units.
 */
#ifndef DW8_RECOMP_CPU_FPU_EXT_H
#define DW8_RECOMP_CPU_FPU_EXT_H

#include <float.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 128-bit extended precision type for DW8_X87_STRICT mode ----
 * On AArch64 (Android/Linux AAPCS64), `long double` is IEEE 754 binary128
 * (LDBL_MANT_DIG == 113). On x86_64, `__float128` provides binary128. */
#if defined(__aarch64__) || (defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ >= 113))
typedef long double dw8_fpu_ext_t;
#elif defined(__SIZEOF_FLOAT128__)
typedef __float128 dw8_fpu_ext_t;
#else
typedef long double dw8_fpu_ext_t;
#endif

static inline int dw8_x87_is_strict(void) {
#ifdef DW8_X87_STRICT
    return 1;
#else
    static int cached = -1;
    if (DW8_UNLIKELY(cached < 0)) {
        const char *e = getenv("DW8_X87_STRICT");
        cached = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
    }
    return cached;
#endif
}

/* Thread-local 128-bit x87 shadow stack for Strict mode */
static _Thread_local dw8_fpu_ext_t g_dw8_x87_ext[8];
static _Thread_local uint64_t      g_dw8_x87_shadow_bits[8];

static inline dw8_fpu_ext_t dw8_x87_get_ext(const CPU *c, int rel_idx) {
    int phys = (c->fpu_top + rel_idx) & 7;
    uint64_t cur_bits = 0;
    memcpy(&cur_bits, &c->st[phys], sizeof(double));
    if (g_dw8_x87_shadow_bits[phys] == cur_bits) {
        return g_dw8_x87_ext[phys];
    }
    return (dw8_fpu_ext_t)c->st[phys];
}

static inline void dw8_x87_set_ext(CPU *c, int rel_idx, dw8_fpu_ext_t val) {
    int phys = (c->fpu_top + rel_idx) & 7;
    double d = (double)val;
    c->st[phys] = d;
    g_dw8_x87_ext[phys] = val;
    memcpy(&g_dw8_x87_shadow_bits[phys], &d, sizeof(double));
}

static inline void fpush_strict(CPU * __restrict c, dw8_fpu_ext_t v) {
    c->fpu_top = (c->fpu_top - 1) & 7;
    c->fpu_sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    dw8_x87_set_ext(c, 0, v);
}

static inline dw8_fpu_ext_t fpop_strict(CPU * __restrict c) {
    dw8_fpu_ext_t v = dw8_x87_get_ext(c, 0);
    c->fpu_top = (c->fpu_top + 1) & 7;
    c->fpu_sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    return v;
}

static inline dw8_fpu_ext_t _dw8_rdf80_ext(uint8_t * __restrict m, uint32_t a) {
    unsigned char b[10];
    memcpy(b, DW8_PTR_M(m, a), 10);
    uint64_t mant;
    uint16_t se;
    memcpy(&mant, b, 8);
    memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -(dw8_fpu_ext_t)0.0 : (dw8_fpu_ext_t)0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (dw8_fpu_ext_t)NAN;
        return sign ? -(dw8_fpu_ext_t)INFINITY : (dw8_fpu_ext_t)INFINITY;
    }
    /* Scale 64-bit integer significand by 2^(exp - 16383 - 63) exactly in binary128 */
    dw8_fpu_ext_t mag = (dw8_fpu_ext_t)mant;
    int shift = exp - 16383 - 63;
    dw8_fpu_ext_t scale = 1.0;
    if (shift > 0) {
        while (shift >= 30) { scale *= (dw8_fpu_ext_t)(1ULL << 30); shift -= 30; }
        if (shift > 0) scale *= (dw8_fpu_ext_t)(1ULL << shift);
        mag *= scale;
    } else if (shift < 0) {
        shift = -shift;
        while (shift >= 30) { scale *= (dw8_fpu_ext_t)(1ULL << 30); shift -= 30; }
        if (shift > 0) scale *= (dw8_fpu_ext_t)(1ULL << shift);
        mag /= scale;
    }
    return sign ? -mag : mag;
}

static inline dw8_fpu_ext_t fpu_binop_strict(CPU *c, dw8_fpu_ext_t a, dw8_fpu_ext_t b, char op) {
    dw8_fpu_ext_t r;
    switch (op) {
        case '+': r = a + b; break;
        case '-': r = a - b; break;
        case '*': r = a * b; break;
        default:  r = a / b; break;
    }
    if (op == '/' && b == (dw8_fpu_ext_t)0.0) {
        fpu_raise(c, (a == (dw8_fpu_ext_t)0.0 || isnan((double)a)) ? FPU_EXC_IE : FPU_EXC_ZE);
    } else if (isnan((double)r)) {
        fpu_raise(c, FPU_EXC_IE);
    } else if (isinf((double)r)) {
        fpu_raise(c, FPU_EXC_OE);
    } else {
        double rd = (double)r;
        if (fpu_is_denormal(rd)) {
            fpu_raise(c, FPU_EXC_DE | FPU_EXC_UE);
        }
        if ((dw8_fpu_ext_t)rd != r) {
            fpu_raise(c, FPU_EXC_PE);
        }
    }
    if (fpu_is_denormal((double)a) || fpu_is_denormal((double)b)) {
        fpu_raise(c, FPU_EXC_DE);
    }
    return r;
}

static inline dw8_fpu_ext_t fpu_sqrt_strict(CPU *c, dw8_fpu_ext_t a) {
    double da = (double)a;
    if (da < 0.0 || isnan(da)) {
        fpu_raise(c, FPU_EXC_IE);
        return (dw8_fpu_ext_t)NAN;
    }
    /* One Newton-Raphson refinement in 128-bit precision from sqrt(da) */
    dw8_fpu_ext_t r = (dw8_fpu_ext_t)sqrt(da);
    if (r > (dw8_fpu_ext_t)0.0 && !isinf((double)r)) {
        r = (dw8_fpu_ext_t)0.5 * (r + a / r);
        r = (dw8_fpu_ext_t)0.5 * (r + a / r);
    }
    if ((dw8_fpu_ext_t)(double)r != r) {
        fpu_raise(c, FPU_EXC_PE);
    }
    if (fpu_is_denormal(da)) fpu_raise(c, FPU_EXC_DE);
    return r;
}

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
 * x87 FNSAVE / FRSTOR (32-bit protected mode, 108-byte state image):
 *   +0  (4B): FCW (low 16 bits)
 *   +4  (4B): FSW (low 16 bits, bits 11..13 = TOP)
 *   +8  (4B): FTW (low 16 bits)
 *   +12..+24: FIP, FCS/FOP, FDP, FDS (16 bytes)
 *   +28..+107 (80B): ST(0)..ST(7) as 80-bit extended doubles
 *
 * FNSAVE resets the FPU to FNINIT state after saving.
 */
static inline void _dw8_op_fnsave(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint32_t sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    _dw8_wr32(m, addr + 0u,  (uint32_t)cpu_get_fcw(c));
    _dw8_wr32(m, addr + 4u,  sw);
    _dw8_wr32(m, addr + 8u,  0u);
    _dw8_wr32(m, addr + 12u, 0u);
    _dw8_wr32(m, addr + 16u, 0u);
    _dw8_wr32(m, addr + 20u, 0u);
    _dw8_wr32(m, addr + 24u, 0u);
    for (uint32_t i = 0; i < 8u; ++i) {
        _dw8_wrf80(m, addr + 28u + i * 10u, c->st[(c->fpu_top + (int)i) & 7]);
    }
    cpu_set_fcw(c, 0x027Fu);
    c->fpu_sw = 0u;
    c->fpu_top = 0;
}

static inline void _dw8_op_frstor(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint16_t cw = _dw8_rd16(m, addr + 0u);
    uint16_t sw = _dw8_rd16(m, addr + 4u);
    (void)_dw8_rd16(m, addr + 8u);
    cpu_set_fcw(c, cw);
    c->fpu_top = (int)((sw >> 11) & 7u);
    c->fpu_sw = (uint32_t)sw;
    for (uint32_t i = 0; i < 8u; ++i) {
        c->st[(c->fpu_top + (int)i) & 7] = _dw8_rdf80(m, addr + 28u + i * 10u);
    }
}

static inline void op_fnsave(CPU * __restrict c, uint32_t addr) {
    _dw8_op_fnsave(DW8_MEM_BASE_PTR, c, addr);
}

static inline void op_frstor(CPU * __restrict c, uint32_t addr) {
    _dw8_op_frstor(DW8_MEM_BASE_PTR, c, addr);
}

#ifdef DW8_USE_LOCAL_MEM
#define op_fnsave(c, addr) _dw8_op_fnsave(_dw8_m, (c), (addr))
#define op_frstor(c, addr) _dw8_op_frstor(_dw8_m, (c), (addr))
#endif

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
