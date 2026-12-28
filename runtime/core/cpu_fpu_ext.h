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
    /* Scale 64-bit integer significand by 2^(eff_exp - 16383 - 63) exactly in binary128 */
    dw8_fpu_ext_t mag = (dw8_fpu_ext_t)mant;
    int eff_exp = (exp == 0) ? 1 : exp;
    int shift = eff_exp - 16383 - 63;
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

static inline void dw8_x87_invalidate_shadow(const CPU *c) {
    for (int p = 0; p < 8; ++p) {
        uint64_t cur_bits = 0;
        memcpy(&cur_bits, &c->st[p], sizeof(double));
        g_dw8_x87_ext[p] = (dw8_fpu_ext_t)0.0;
        /* Invert current double bit-pattern so dw8_x87_get_ext() never matches stale shadow bits. */
        g_dw8_x87_shadow_bits[p] = ~cur_bits;
    }
}

static inline void _dw8_ext_to_f80_parts(dw8_fpu_ext_t v, uint64_t *out_mant, uint16_t *out_se) {
#if defined(__aarch64__) || (defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ >= 113)) || defined(__SIZEOF_FLOAT128__)
    /* Direct IEEE-754 binary128 -> x87 80-bit extended conversion (round-to-nearest-even, zero libm deps).
     * Both formats share the exact 15-bit exponent bias (16383). */
    uint64_t lo = 0, hi = 0;
    unsigned char raw16[16];
    memcpy(raw16, &v, 16);
    memcpy(&lo, raw16, 8);
    memcpy(&hi, raw16 + 8, 8);

    uint16_t sign  = (uint16_t)((hi >> 63) & 1u);
    uint16_t exp15 = (uint16_t)((hi >> 48) & 0x7FFFu);
    uint64_t f_hi  = hi & 0x0000FFFFFFFFFFFFULL;
    uint64_t f_lo  = lo;

    uint64_t mant = 0;
    uint16_t se   = (uint16_t)(sign << 15);

    if (exp15 == 0u && f_hi == 0ULL && f_lo == 0ULL) {
        /* +/-0.0 */
        mant = 0ULL;
    } else if (exp15 == 0x7FFFu) {
        se |= 0x7FFFu;
        if (f_hi == 0ULL && f_lo == 0ULL) {
            /* +/-Infinity: explicit J-bit = 1, fraction = 0 */
            mant = 0x8000000000000000ULL;
        } else {
            /* QNaN: explicit J-bit = 1, quiet bit 62 = 1 + top payload bits */
            mant = 0xC000000000000000ULL | (f_hi << 15) | (f_lo >> 49);
        }
    } else if (exp15 == 0u) {
        /* 80-bit subnormal (exp == 0, J-bit == 0): top 63 bits of 112-bit fraction */
        mant = (f_hi << 15) | (f_lo >> 49);
        uint64_t rem  = f_lo & ((1ULL << 49) - 1ULL);
        uint64_t half = 1ULL << 48;
        if (rem > half || (rem == half && (mant & 1ULL))) {
            mant++;
            if (mant & 0x8000000000000000ULL) {
                /* Rounded up into smallest normal 80-bit number */
                se |= 1u;
            }
        }
    } else {
        /* Normal: explicit J-bit = 1 + top 63 bits of 112-bit fraction */
        mant = 0x8000000000000000ULL | (f_hi << 15) | (f_lo >> 49);
        uint64_t rem  = f_lo & ((1ULL << 49) - 1ULL);
        uint64_t half = 1ULL << 48;
        uint16_t e_out = exp15;
        if (rem > half || (rem == half && (mant & 1ULL))) {
            if (mant == 0xFFFFFFFFFFFFFFFFULL) {
                mant = 0x8000000000000000ULL;
                e_out++;
                if (e_out >= 0x7FFFu) {
                    e_out = 0x7FFFu;
                }
            } else {
                mant++;
            }
        }
        se |= (uint16_t)(e_out & 0x7FFFu);
    }
    *out_mant = mant;
    *out_se   = se;
#else
    unsigned char b[10];
    _dw8_wrf80(b - 0, 0u, (double)v);
    memcpy(out_mant, b, 8);
    memcpy(out_se, b + 8, 2);
#endif
}

static inline void _dw8_wrf80_ext(uint8_t * __restrict m, uint32_t a, dw8_fpu_ext_t v) {
    unsigned char b[10];
    uint64_t mant = 0;
    uint16_t se = 0;
    _dw8_ext_to_f80_parts(v, &mant, &se);
    memcpy(b, &mant, 8);
    memcpy(b + 8, &se, 2);
    memcpy(DW8_PTR_M(m, a), b, 10);
}

static inline uint32_t _dw8_fpu_tag_from_f80(uint64_t mant, uint16_t se) {
    uint16_t exp = (uint16_t)(se & 0x7FFFu);
    if (exp == 0u && mant == 0ULL) {
        return 1u; /* 01 = Zero */
    }
    if (exp == 0x7FFFu || exp == 0u || (mant & 0x8000000000000000ULL) == 0ULL) {
        return 2u; /* 10 = Special (NaN, +/-Inf, Denormal, Unnormal) */
    }
    return 0u;     /* 00 = Valid */
}

static inline uint32_t _dw8_fpu_tag_from_f64(double v) {
    switch (fpclassify(v)) {
        case FP_ZERO:   return 1u; /* 01 = Zero */
        case FP_NORMAL: return 0u; /* 00 = Valid */
        default:        return 2u; /* 10 = Special (NaN, +/-Inf, Subnormal) */
    }
}

/*
 * x87 FNSAVE / FRSTOR (32-bit protected mode, 108-byte state image):
 *   +0  (4B): FCW (low 16 bits)
 *   +4  (4B): FSW (low 16 bits, bits 11..13 = TOP)
 *   +8  (4B): FTW (low 16 bits, 2-bit tag per physical slot 0..7)
 *   +12..+24: FIP, FCS/FOP, FDP, FDS (16 bytes)
 *   +28..+107 (80B): ST(0)..ST(7) as 80-bit extended doubles
 *
 * FNSAVE resets the FPU to FNINIT state and invalidates g_dw8_x87_shadow_bits.
 */
static inline void _dw8_op_fnsave(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint32_t sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    uint32_t ftw = 0u;
    int strict = dw8_x87_is_strict();

    for (uint32_t i = 0; i < 8u; ++i) {
        int phys = (c->fpu_top + (int)i) & 7;
        uint32_t slot_addr = addr + 28u + i * 10u;
        uint32_t tag;
        if (strict) {
            dw8_fpu_ext_t ev = dw8_x87_get_ext(c, (int)i);
            uint64_t mant = 0;
            uint16_t se = 0;
            _dw8_ext_to_f80_parts(ev, &mant, &se);
            unsigned char b[10];
            memcpy(b, &mant, 8);
            memcpy(b + 8, &se, 2);
            memcpy(DW8_PTR_M(m, slot_addr), b, 10);
            tag = _dw8_fpu_tag_from_f80(mant, se);
        } else {
            double dv = c->st[phys];
            _dw8_wrf80(m, slot_addr, dv);
            tag = _dw8_fpu_tag_from_f64(dv);
        }
        ftw |= (tag & 3u) << (2 * phys);
    }

    _dw8_wr32(m, addr + 0u,  (uint32_t)cpu_get_fcw(c));
    _dw8_wr32(m, addr + 4u,  sw);
    _dw8_wr32(m, addr + 8u,  ftw);
    _dw8_wr32(m, addr + 12u, 0u);
    _dw8_wr32(m, addr + 16u, 0u);
    _dw8_wr32(m, addr + 20u, 0u);
    _dw8_wr32(m, addr + 24u, 0u);

    cpu_set_fcw(c, 0x027Fu);
    c->fpu_sw = 0u;
    c->fpu_top = 0;
    dw8_x87_invalidate_shadow(c);
}

static inline void _dw8_op_frstor(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint16_t cw = _dw8_rd16(m, addr + 0u);
    uint16_t sw = _dw8_rd16(m, addr + 4u);
    (void)_dw8_rd16(m, addr + 8u);
    cpu_set_fcw(c, cw);
    c->fpu_top = (int)((sw >> 11) & 7u);
    c->fpu_sw = (uint32_t)sw;
    if (dw8_x87_is_strict()) {
        for (uint32_t i = 0; i < 8u; ++i) {
            dw8_x87_set_ext(c, (int)i, _dw8_rdf80_ext(m, addr + 28u + i * 10u));
        }
    } else {
        for (uint32_t i = 0; i < 8u; ++i) {
            dw8_x87_set_ext(c, (int)i, (dw8_fpu_ext_t)_dw8_rdf80(m, addr + 28u + i * 10u));
        }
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
