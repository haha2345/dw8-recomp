/*
 * runtime/core/cpu.h
 *
 * Portable 64-bit-host (Linux x86_64 & Android ARM64) CPU runtime header for
 * dw8-recomp, compatible with pcrecomp lift32_cpu.py generated C code.
 *
 * All guest 32-bit addresses are translated through a 4 GiB flat virtual
 * address window `g_dw8_mem_base` (reserved with mmap PROT_NONE, committed on
 * demand), allowing Launch.exe to live at its native 0x00400000 ImageBase on
 * both x86_64 and Android ARM64 without host pointer truncation or alignment UB.
 */
#ifndef DW8_RECOMP_CPU_H
#define DW8_RECOMP_CPU_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define DW8_LIKELY(x)   __builtin_expect(!!(x), 1)
#define DW8_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define DW8_LIKELY(x)   (x)
#define DW8_UNLIKELY(x) (x)
#endif

/* ---- Flat 4 GiB guest address window ---- */
extern uint8_t *g_dw8_mem_base;
extern uint32_t g_image_delta;

#define DW8_PTR(a) ((void *)(g_dw8_mem_base + (uint64_t)(uint32_t)(a)))
#define GVA(abs)   ((uint32_t)((abs) + g_image_delta))

/* ---- SSE 128-bit register union ---- */
typedef union {
    float    f32[4];
    double   f64[2];
    uint32_t u32[4];
    uint64_t u64[2];
    int32_t  i32[4];
    uint16_t u16[8];
    int16_t  i16[8];
    uint8_t  u8[16];
    int8_t   i8[16];
    int64_t  i64[2];
} XMM;

/* ---- Reentrant per-thread x86-32 CPU state ---- */
typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t eip;
    uint32_t cf, zf, sf, of, pf, af, df;
    double   st[8];
    int      fpu_top;
    XMM      xmm[8];
    uint32_t fpu_sw;
    uint16_t cs, ds, es, fs, gs, ss;
    uint32_t fs_base;
} CPU;

typedef void (*dw8_lifted_fn)(CPU *c);

/* Central indirect/direct call & import/COM thunk dispatcher */
void dispatch(CPU *c, uint32_t target_va);

/* Diagnostic handler for any remaining unimplemented instruction */
void dw8_recomp_todo(uint32_t va, const char *text);

#ifndef RECOMP_TODO
#define RECOMP_TODO(va, text) dw8_recomp_todo((va), (text))
#endif

/* ---- Partial register access ---- */
#define R8L(r)        ((uint8_t)(r))
#define R8H(r)        ((uint8_t)((r) >> 8))
#define R16(r)        ((uint16_t)(r))
#define SET8L(r, v)   ((r) = ((r) & 0xFFFFFF00u) | (uint8_t)(v))
#define SET8H(r, v)   ((r) = ((r) & 0xFFFF00FFu) | ((uint32_t)(uint8_t)(v) << 8))
#define SET16(r, v)   ((r) = ((r) & 0xFFFF0000u) | (uint16_t)(v))

/* ---- Unaligned-safe guest memory reads/writes (x86_64 & ARM64) ---- */
static inline uint8_t  rd8 (uint32_t a) { return *(uint8_t *)DW8_PTR(a); }
static inline uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, DW8_PTR(a), 2); return v; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, DW8_PTR(a), 4); return v; }
static inline uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, DW8_PTR(a), 8); return v; }
static inline void wr8 (uint32_t a, uint8_t  v) { *(uint8_t *)DW8_PTR(a) = v; }
static inline void wr16(uint32_t a, uint16_t v) { memcpy(DW8_PTR(a), &v, 2); }
static inline void wr32(uint32_t a, uint32_t v) { memcpy(DW8_PTR(a), &v, 4); }
static inline void wr64(uint32_t a, uint64_t v) { memcpy(DW8_PTR(a), &v, 8); }

/* ---- Simulated FS segment (per-thread TIB / SEH chain) ---- */
#define FS_RD8(c, off)      rd8 ((c)->fs_base + (off))
#define FS_RD16(c, off)     rd16((c)->fs_base + (off))
#define FS_RD32(c, off)     rd32((c)->fs_base + (off))
#define FS_WR8(c, off, v)   wr8 ((c)->fs_base + (off), (uint8_t )(v))
#define FS_WR16(c, off, v)  wr16((c)->fs_base + (off), (uint16_t)(v))
#define FS_WR32(c, off, v)  wr32((c)->fs_base + (off), (uint32_t)(v))

/* ---- LOCK-prefixed atomics (sequentially consistent for ARM64 weak memory model) ---- */
static inline uint32_t atomic_xadd32(uint32_t a, uint32_t v) {
    return __atomic_fetch_add((uint32_t *)DW8_PTR(a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_cmpxchg32(uint32_t a, uint32_t cmp, uint32_t nv) {
    uint32_t expected = cmp;
    __atomic_compare_exchange_n((uint32_t *)DW8_PTR(a), &expected, nv, 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline uint32_t atomic_xchg32(uint32_t a, uint32_t v) {
    return __atomic_exchange_n((uint32_t *)DW8_PTR(a), v, __ATOMIC_SEQ_CST);
}

/* ---- EFLAGS ---- */
static inline uint32_t eflags_pack(CPU * __restrict c) {
    return 0x202u | (c->cf) | (c->pf << 2) | (c->af << 4) |
           (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11);
}
static inline void eflags_unpack(CPU * __restrict c, uint32_t v) {
    c->cf = v & 1; c->pf = (v >> 2) & 1; c->af = (v >> 4) & 1;
    c->zf = (v >> 6) & 1; c->sf = (v >> 7) & 1; c->df = (v >> 10) & 1; c->of = (v >> 11) & 1;
}

/* ---- Stack ---- */
#ifndef STACK_BASE
#define STACK_BASE(c) 0u
#endif
static inline void push32(CPU * __restrict c, uint32_t v) { c->esp -= 4; wr32(STACK_BASE(c) + c->esp, v); }
static inline uint32_t pop32(CPU * __restrict c) { uint32_t v = rd32(STACK_BASE(c) + c->esp); c->esp += 4; return v; }

/* ---- Flag helpers ---- */
static inline uint32_t parity8(uint8_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)(__builtin_parity((unsigned)v) ^ 1u);
#else
    v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return (~v) & 1;
#endif
}
static inline void flags_logic32(CPU * __restrict c, uint32_t r) {
    c->cf = 0; c->of = 0; c->sf = r >> 31; c->zf = (r == 0); c->pf = parity8((uint8_t)r);
}
static inline void flags_logic8(CPU * __restrict c, uint8_t r) {
    c->cf = 0; c->of = 0; c->sf = (r >> 7) & 1; c->zf = (r == 0); c->pf = parity8(r);
}
static inline uint32_t flags_sub32(CPU * __restrict c, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    c->cf = (a < b); c->zf = (r == 0); c->sf = r >> 31;
    c->of = (((a ^ b) & (a ^ r)) >> 31) & 1; c->af = ((a ^ b ^ r) >> 4) & 1;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add32(CPU * __restrict c, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    c->cf = (r < a); c->zf = (r == 0); c->sf = r >> 31;
    c->of = ((~(a ^ b) & (a ^ r)) >> 31) & 1; c->af = ((a ^ b ^ r) >> 4) & 1;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_inc32(CPU * __restrict c, uint32_t a) {
    uint32_t keepcf = c->cf, r = flags_add32(c, a, 1); c->cf = keepcf; return r;
}
static inline uint32_t flags_dec32(CPU * __restrict c, uint32_t a) {
    uint32_t keepcf = c->cf, r = flags_sub32(c, a, 1); c->cf = keepcf; return r;
}

static inline uint32_t mask_sz(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t sign_sz(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }

static inline uint32_t flags_sub(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a - b) & m;
    c->cf = (a < b); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a + b) & m;
    c->cf = (r < a); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_logicz(CPU * __restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); r &= m;
    c->cf = 0; c->of = 0; c->sf = (r & s) != 0; c->zf = (r == 0);
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_incs(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_add(c, a, 1, sz); c->cf = keep; return r;
}
static inline uint32_t flags_decs(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_sub(c, a, 1, sz); c->cf = keep; return r;
}

/* ---- Minimal / partial-liveness flag helpers (no parity8 / AF overhead) ---- */
static inline uint32_t flags_logic_zf(CPU * __restrict c, uint32_t r, int sz) {
    r &= mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_logic_cf_zf(CPU * __restrict c, uint32_t r, int sz) {
    r &= mask_sz(sz);
    c->cf = 0; c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_logic_zsf(CPU * __restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0; c->zf = (r == 0); c->sf = (r & s) != 0;
    return r;
}
static inline uint32_t flags_sub_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    c->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_cf_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    c->cf = (a < b);
    c->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_no_pf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a - b) & m;
    c->cf = (a < b); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0;
    return r;
}
static inline uint32_t flags_add_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    uint32_t r = (a + b) & m;
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_add_no_pf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a + b) & m;
    c->cf = (r < a); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0;
    return r;
}
static inline uint32_t flags_inc_no_pf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    uint32_t r = (a + 1u) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (r == s);
    return r;
}
static inline uint32_t flags_dec_no_pf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m;
    uint32_t r = (a - 1u) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (a == s);
    return r;
}
static inline uint32_t flags_inc_zf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_dec_zf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_inc_sf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    c->sf = (r & sign_sz(sz)) != 0;
    return r;
}
static inline uint32_t flags_dec_sf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    c->sf = (r & sign_sz(sz)) != 0;
    return r;
}
static inline uint32_t op_shl_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    return (v << cnt) & mask_sz(sz);
}
static inline uint32_t op_shr_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    return (v & mask_sz(sz)) >> cnt;
}
static inline uint32_t op_sar_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    int32_t sv = (sz == 1) ? (int32_t)(int8_t)v : (sz == 2) ? (int32_t)(int16_t)v : (int32_t)v;
    return (uint32_t)(sv >> cnt) & mask_sz(sz);
}
static inline uint32_t flags_adc(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), cin = c->cf & 1;
    a &= m; b &= m; uint64_t full = (uint64_t)a + b + cin; uint32_t r = (uint32_t)full & m;
    c->cf = (full >> (sz * 8)) & 1; c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_sbb(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), bin = c->cf & 1;
    a &= m; b &= m; uint64_t full = (uint64_t)a - b - bin; uint32_t r = (uint32_t)full & m;
    c->cf = (full >> (sz * 8)) & 1; c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}

/* ---- Shifts & rotates ---- */
static inline uint32_t op_shl(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); cnt &= 31; if (!cnt) return v & m;
    c->cf = (v >> (sz * 8 - cnt)) & 1; uint32_t r = (v << cnt) & m;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shr(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); v &= m; cnt &= 31; if (!cnt) return v;
    c->cf = (v >> (cnt - 1)) & 1; uint32_t r = v >> cnt;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_sar(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); v &= m; cnt &= 31; if (!cnt) return v;
    uint32_t ext = (v & s) ? (m << (sz * 8 - cnt)) & m : 0;
    c->cf = (v >> (cnt - 1)) & 1; uint32_t r = ((v >> cnt) | ext) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_rol(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v << cnt) | (v >> (w - cnt))) & m;
    c->cf = r & 1; c->of = (((r >> (w - 1)) & 1) ^ (c->cf & 1)); return r;
}
static inline uint32_t op_ror(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v >> cnt) | (v << (w - cnt))) & m;
    c->cf = (r >> (w - 1)) & 1;
    c->of = (((r >> (w - 1)) & 1) ^ ((r >> (w - 2)) & 1)); return r;
}
static inline uint32_t op_bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}
static inline uint32_t op_shld(CPU * __restrict c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d << cnt) | (s >> (w - cnt))) & m;
    c->cf = (d >> (w - cnt)) & 1;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shrd(CPU * __restrict c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d >> cnt) | (s << (w - cnt))) & m;
    c->cf = (d >> (cnt - 1)) & 1;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_bsf(CPU * __restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8;
    for (i = 0; i < n; i++) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bsr(CPU * __restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
#if defined(__GNUC__) || defined(__clang__)
    return 31u - (uint32_t)__builtin_clz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8;
    for (i = n; i-- > 0; ) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bittest(CPU * __restrict c, uint32_t d, uint32_t bit, int sz, int op) {
    uint32_t mask = 1u << (bit & ((uint32_t)sz * 8 - 1));
    c->cf = (d & mask) ? 1 : 0;
    switch (op) {
        case 1: return d | mask;
        case 2: return d & ~mask;
        case 3: return d ^ mask;
        default: return d;
    }
}
static inline uint32_t op_rcl(CPU * __restrict c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8, i;
    uint32_t mask = (n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1); if (cnt == 0) return d;
    for (i = 0; i < cnt; i++) {
        uint32_t top = (d >> (n - 1)) & 1u;
        d = ((d << 1) | c->cf) & mask; c->cf = top;
    }
    if (cnt == 1) c->of = (uint32_t)(((d >> (n - 1)) & 1u) ^ c->cf);
    return d;
}
static inline uint32_t op_rcr(CPU * __restrict c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8, i;
    uint32_t mask = (n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1); if (cnt == 0) return d;
    if (cnt == 1) c->of = (uint32_t)((((d >> 1) | (c->cf << (n - 1))) >> (n - 1)) & 1u)
                        ^ (uint32_t)((((d >> 1) | (c->cf << (n - 1))) >> (n - 2)) & 1u);
    for (i = 0; i < cnt; i++) {
        uint32_t bot = d & 1u;
        d = ((d >> 1) | (c->cf << (n - 1))) & mask; c->cf = bot;
    }
    return d;
}
static inline uint32_t shr32(CPU * __restrict c, uint32_t v, uint32_t cnt) { return op_shr(c, v, cnt, 4); }
static inline uint32_t shl32(CPU * __restrict c, uint32_t v, uint32_t cnt) { return op_shl(c, v, cnt, 4); }
static inline uint8_t  shr8 (CPU * __restrict c, uint8_t  v, uint32_t cnt) { return (uint8_t)op_shr(c, v, cnt, 1); }

/* ---- x87 FPU ---- */
static inline void   fpush(CPU * __restrict c, double v) { c->fpu_top = (c->fpu_top - 1) & 7; c->st[c->fpu_top] = v; }
static inline double fpop(CPU * __restrict c) { double v = c->st[c->fpu_top]; c->fpu_top = (c->fpu_top + 1) & 7; return v; }
static inline double *fst(CPU * __restrict c, int i) { return &c->st[(c->fpu_top + i) & 7]; }

static inline double rdf32(uint32_t a) { float  f; memcpy(&f, DW8_PTR(a), 4); return (double)f; }
static inline double rdf64(uint32_t a) { double d; memcpy(&d, DW8_PTR(a), 8); return d; }
static inline double rdi16(uint32_t a) { int16_t i; memcpy(&i, DW8_PTR(a), 2); return (double)i; }
static inline double rdi32(uint32_t a) { int32_t i; memcpy(&i, DW8_PTR(a), 4); return (double)i; }
static inline double rdi64(uint32_t a) { int64_t i; memcpy(&i, DW8_PTR(a), 8); return (double)i; }
static inline void   wrf32(uint32_t a, double v) { float  f = (float)v; memcpy(DW8_PTR(a), &f, 4); }
static inline void   wrf64(uint32_t a, double v) { memcpy(DW8_PTR(a), &v, 8); }
static inline void   wri32(uint32_t a, double v) { int32_t i = (int32_t)nearbyint(v); memcpy(DW8_PTR(a), &i, 4); }
static inline void   wri16(uint32_t a, double v) { int16_t i = (int16_t)nearbyint(v); memcpy(DW8_PTR(a), &i, 2); }
static inline void   wri64(uint32_t a, double v) { int64_t i = (int64_t)nearbyint(v); memcpy(DW8_PTR(a), &i, 8); }

static inline void fcompare(CPU * __restrict c, double a, double b) {
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if      (a > b)  { /* 000 */ }
    else if (a < b)  sw |= 0x0100u;
    else if (a == b) sw |= 0x4000u;
    else             sw |= 0x4700u;
    c->fpu_sw = sw;
}
static inline void fcompare_eflags(CPU * __restrict c, double a, double b) {
    c->of = c->sf = c->af = 0;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
static inline void do_sahf(CPU * __restrict c, uint8_t ah) {
    c->cf = ah & 1; c->pf = (ah >> 2) & 1; c->af = (ah >> 4) & 1;
    c->zf = (ah >> 6) & 1; c->sf = (ah >> 7) & 1;
}

/* ---- SSE / SSE2 / SSE3 ---- */
static inline float  rdss(uint32_t a) { float  f; memcpy(&f, DW8_PTR(a), 4); return f; }
static inline double rdsd(uint32_t a) { double d; memcpy(&d, DW8_PTR(a), 8); return d; }
static inline XMM    rdxm(uint32_t a) { XMM x;    memcpy(&x, DW8_PTR(a), 16); return x; }
static inline void   wrss(uint32_t a, float  v) { memcpy(DW8_PTR(a), &v, 4); }
static inline void   wrsd(uint32_t a, double v) { memcpy(DW8_PTR(a), &v, 8); }
static inline void   wrxm(uint32_t a, XMM    v) { memcpy(DW8_PTR(a), &v, 16); }

static inline void sse_load_ss(XMM *d, float  v) { d->u64[0] = 0; d->u64[1] = 0; d->f32[0] = v; }
static inline void sse_load_sd(XMM *d, double v) { d->u64[0] = 0; d->u64[1] = 0; d->f64[0] = v; }

static inline void sse_compare(CPU * __restrict c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
static inline float  sse_minf(float  d, float  s) { return (d < s) ? d : s; }
static inline float  sse_maxf(float  d, float  s) { return (d > s) ? d : s; }
static inline double sse_mind(double d, double s) { return (d < s) ? d : s; }
static inline double sse_maxd(double d, double s) { return (d > s) ? d : s; }
static inline int32_t sse_cvtt_i32(double v) {
    return (v >= -2147483648.0 && v < 2147483648.0) ? (int32_t)v : (int32_t)0x80000000;
}
static inline int8_t   sse_sat_i8 (int32_t v) { return v >  127 ?  127 : v < -128 ? -128 : (int8_t)v; }
static inline int16_t  sse_sat_i16(int32_t v) { return v >  32767 ?  32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint8_t  sse_sat_u8 (int32_t v) { return v >  255 ?  255 : v < 0 ? 0 : (uint8_t)v; }
static inline uint16_t sse_sat_u16(int32_t v) { return v >  65535 ?  65535 : v < 0 ? 0 : (uint16_t)v; }

/* ---- DW8-specific extended opcode helpers (covering all 90 PoC TODOs) ---- */
static inline void op_pause(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static inline void sse_haddps(XMM *d, XMM s) {
    XMM r;
    r.f32[0] = d->f32[0] + d->f32[1];
    r.f32[1] = d->f32[2] + d->f32[3];
    r.f32[2] = s.f32[0] + s.f32[1];
    r.f32[3] = s.f32[2] + s.f32[3];
    *d = r;
}

static inline void sse_movlhps(XMM *d, XMM s) {
    d->u64[1] = s.u64[0];
}

static inline void sse_pmaxsw(XMM *d, XMM s) {
    for (int i = 0; i < 8; i++) {
        d->i16[i] = (d->i16[i] > s.i16[i]) ? d->i16[i] : s.i16[i];
    }
}

static inline void op_xlatb(CPU * __restrict c) {
    SET8L(c->eax, rd8(c->ebx + (uint32_t)R8L(c->eax)));
}

static inline void op_cpuid(CPU * __restrict c) {
    uint32_t leaf = c->eax;
    if (leaf == 0) {
        c->eax = 1;
        c->ebx = 0x756E6547u; /* "Genu" */
        c->edx = 0x49656E69u; /* "ineI" */
        c->ecx = 0x6C65746Eu; /* "ntel" */
    } else if (leaf == 1) {
        c->eax = 0x000006F6u; /* Core 2 family/model */
        c->ebx = 0x00040800u; /* 4 logical procs, 64B cache line */
        c->ecx = 0x00000001u; /* SSE3 */
        /* FPU|TSC|MSR|CX8|SEP|CMOV|CLFLUSH|MMX|FXSR|SSE|SSE2 */
        c->edx = 0x0780A9BFu;
    } else {
        c->eax = c->ebx = c->ecx = c->edx = 0;
    }
}

/* ---- Bit string ops ---- */
static inline uint32_t bit_string_op(CPU * __restrict c, uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = rd32(a);
    c->cf = (w >> b) & 1u;
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) wr32(a, w);
    return c->cf;
}
static inline uint32_t bit_reg_op(CPU *c, uint32_t *r, uint32_t idx, int op) {
    unsigned b = idx & 31u;
    c->cf = (*r >> b) & 1u;
    if      (op == 1) *r |=  (1u << b);
    else if (op == 2) *r &= ~(1u << b);
    else if (op == 3) *r ^=  (1u << b);
    return c->cf;
}

/* ---- 80-bit extended precision ---- */
static inline double rdf80(uint32_t a) {
    unsigned char b[10];
    memcpy(b, DW8_PTR(a), 10);
    uint64_t mant; uint16_t se;
    memcpy(&mant, b, 8); memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (double)NAN;
        return sign ? -(double)INFINITY : (double)INFINITY;
    }
    double m = (double)mant * 5.4210108624275222e-20;
    return ldexp(sign ? -m : m, exp - 16383 + 1);
}
static inline void wrf80(uint32_t a, double v) {
    unsigned char b[10];
    uint64_t mant = 0; uint16_t se = 0;
    memset(b, 0, sizeof b);
    if (v != v) {
        se = 0x7FFF; mant = 0xC000000000000000ull;
    } else if (v == (double)INFINITY || v == -(double)INFINITY) {
        se = 0x7FFF; mant = 0x8000000000000000ull;
        if (v < 0) se |= 0x8000;
    } else if (v != 0.0) {
        int e;
        double m = frexp(signbit(v) ? -v : v, &e);
        mant = (uint64_t)ldexp(m, 64);
        se = (uint16_t)((e - 1 + 16383) & 0x7FFF);
        if (signbit(v)) se |= 0x8000;
    } else if (signbit(v)) {
        se = 0x8000;
    }
    memcpy(b, &mant, 8); memcpy(b + 8, &se, 2);
    memcpy(DW8_PTR(a), b, 10);
}
static inline double fprem_op(CPU * __restrict c, double a, double b) {
    c->fpu_sw &= ~0x0400u;
    return fmod(a, b);
}

/* ---- Alias-free local-memory helpers (parameterized on uint8_t * __restrict m) ---- */
#define DW8_PTR_M(m, a) ((void *)((m) + (uint64_t)(uint32_t)(a)))

static inline uint8_t  _dw8_rd8 (uint8_t * __restrict m, uint32_t a) { return *(uint8_t *)DW8_PTR_M(m, a); }
static inline uint16_t _dw8_rd16(uint8_t * __restrict m, uint32_t a) { uint16_t v; memcpy(&v, DW8_PTR_M(m, a), 2); return v; }
static inline uint32_t _dw8_rd32(uint8_t * __restrict m, uint32_t a) { uint32_t v; memcpy(&v, DW8_PTR_M(m, a), 4); return v; }
static inline uint64_t _dw8_rd64(uint8_t * __restrict m, uint32_t a) { uint64_t v; memcpy(&v, DW8_PTR_M(m, a), 8); return v; }
static inline void     _dw8_wr8 (uint8_t * __restrict m, uint32_t a, uint8_t  v) { *(uint8_t *)DW8_PTR_M(m, a) = v; }
static inline void     _dw8_wr16(uint8_t * __restrict m, uint32_t a, uint16_t v) { memcpy(DW8_PTR_M(m, a), &v, 2); }
static inline void     _dw8_wr32(uint8_t * __restrict m, uint32_t a, uint32_t v) { memcpy(DW8_PTR_M(m, a), &v, 4); }
static inline void     _dw8_wr64(uint8_t * __restrict m, uint32_t a, uint64_t v) { memcpy(DW8_PTR_M(m, a), &v, 8); }

static inline void     _dw8_push32(uint8_t * __restrict m, CPU * __restrict c, uint32_t v) { c->esp -= 4; _dw8_wr32(m, STACK_BASE(c) + c->esp, v); }
static inline uint32_t _dw8_pop32 (uint8_t * __restrict m, CPU * __restrict c) { uint32_t v = _dw8_rd32(m, STACK_BASE(c) + c->esp); c->esp += 4; return v; }

static inline double _dw8_rdf32(uint8_t * __restrict m, uint32_t a) { float   f; memcpy(&f, DW8_PTR_M(m, a), 4); return (double)f; }
static inline double _dw8_rdf64(uint8_t * __restrict m, uint32_t a) { double  d; memcpy(&d, DW8_PTR_M(m, a), 8); return d; }
static inline double _dw8_rdi16(uint8_t * __restrict m, uint32_t a) { int16_t i; memcpy(&i, DW8_PTR_M(m, a), 2); return (double)i; }
static inline double _dw8_rdi32(uint8_t * __restrict m, uint32_t a) { int32_t i; memcpy(&i, DW8_PTR_M(m, a), 4); return (double)i; }
static inline double _dw8_rdi64(uint8_t * __restrict m, uint32_t a) { int64_t i; memcpy(&i, DW8_PTR_M(m, a), 8); return (double)i; }
static inline void   _dw8_wrf32(uint8_t * __restrict m, uint32_t a, double v) { float   f = (float)v; memcpy(DW8_PTR_M(m, a), &f, 4); }
static inline void   _dw8_wrf64(uint8_t * __restrict m, uint32_t a, double v) { memcpy(DW8_PTR_M(m, a), &v, 8); }
static inline void   _dw8_wri32(uint8_t * __restrict m, uint32_t a, double v) { int32_t i = (int32_t)nearbyint(v); memcpy(DW8_PTR_M(m, a), &i, 4); }
static inline void   _dw8_wri16(uint8_t * __restrict m, uint32_t a, double v) { int16_t i = (int16_t)nearbyint(v); memcpy(DW8_PTR_M(m, a), &i, 2); }
static inline void   _dw8_wri64(uint8_t * __restrict m, uint32_t a, double v) { int64_t i = (int64_t)nearbyint(v); memcpy(DW8_PTR_M(m, a), &i, 8); }

static inline float  _dw8_rdss(uint8_t * __restrict m, uint32_t a) { float  f; memcpy(&f, DW8_PTR_M(m, a), 4); return f; }
static inline double _dw8_rdsd(uint8_t * __restrict m, uint32_t a) { double d; memcpy(&d, DW8_PTR_M(m, a), 8); return d; }
static inline XMM    _dw8_rdxm(uint8_t * __restrict m, uint32_t a) { XMM x;    memcpy(&x, DW8_PTR_M(m, a), 16); return x; }
static inline void   _dw8_wrss(uint8_t * __restrict m, uint32_t a, float  v) { memcpy(DW8_PTR_M(m, a), &v, 4); }
static inline void   _dw8_wrsd(uint8_t * __restrict m, uint32_t a, double v) { memcpy(DW8_PTR_M(m, a), &v, 8); }
static inline void   _dw8_wrxm(uint8_t * __restrict m, uint32_t a, XMM    v) { memcpy(DW8_PTR_M(m, a), &v, 16); }

static inline uint32_t _dw8_atomic_xadd32(uint8_t * __restrict m, uint32_t a, uint32_t v) {
    return __atomic_fetch_add((uint32_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t _dw8_atomic_cmpxchg32(uint8_t * __restrict m, uint32_t a, uint32_t cmp, uint32_t nv) {
    uint32_t expected = cmp;
    __atomic_compare_exchange_n((uint32_t *)DW8_PTR_M(m, a), &expected, nv, 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline uint32_t _dw8_atomic_xchg32(uint8_t * __restrict m, uint32_t a, uint32_t v) {
    return __atomic_exchange_n((uint32_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline void _dw8_op_xlatb(uint8_t * __restrict m, CPU * __restrict c) {
    SET8L(c->eax, _dw8_rd8(m, c->ebx + (uint32_t)R8L(c->eax)));
}
static inline uint32_t _dw8_bit_string_op(uint8_t * __restrict m, CPU * __restrict c,
                                          uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = _dw8_rd32(m, a);
    c->cf = (w >> b) & 1u;
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) _dw8_wr32(m, a, w);
    return c->cf;
}
static inline double _dw8_rdf80(uint8_t * __restrict m, uint32_t a) {
    unsigned char b[10];
    memcpy(b, DW8_PTR_M(m, a), 10);
    uint64_t mant; uint16_t se;
    memcpy(&mant, b, 8); memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (double)NAN;
        return sign ? -(double)INFINITY : (double)INFINITY;
    }
    double val = (double)mant * 5.4210108624275222e-20;
    return ldexp(sign ? -val : val, exp - 16383 + 1);
}
static inline void _dw8_wrf80(uint8_t * __restrict m, uint32_t a, double v) {
    unsigned char b[10];
    uint64_t mant = 0; uint16_t se = 0;
    memset(b, 0, sizeof b);
    if (v != v) {
        se = 0x7FFF; mant = 0xC000000000000000ull;
    } else if (v == (double)INFINITY || v == -(double)INFINITY) {
        se = 0x7FFF; mant = 0x8000000000000000ull;
        if (v < 0) se |= 0x8000;
    } else if (v != 0.0) {
        int e;
        double f = frexp(signbit(v) ? -v : v, &e);
        mant = (uint64_t)ldexp(f, 64);
        se = (uint16_t)((e - 1 + 16383) & 0x7FFF);
        if (signbit(v)) se |= 0x8000;
    } else if (signbit(v)) {
        se = 0x8000;
    }
    memcpy(b, &mant, 8); memcpy(b + 8, &se, 2);
    memcpy(DW8_PTR_M(m, a), b, 10);
}

#ifdef DW8_USE_LOCAL_MEM
#define rd8(a)                       _dw8_rd8(_dw8_m, (a))
#define rd16(a)                      _dw8_rd16(_dw8_m, (a))
#define rd32(a)                      _dw8_rd32(_dw8_m, (a))
#define rd64(a)                      _dw8_rd64(_dw8_m, (a))
#define wr8(a, v)                    _dw8_wr8(_dw8_m, (a), (v))
#define wr16(a, v)                   _dw8_wr16(_dw8_m, (a), (v))
#define wr32(a, v)                   _dw8_wr32(_dw8_m, (a), (v))
#define wr64(a, v)                   _dw8_wr64(_dw8_m, (a), (v))
#undef  FS_RD8
#undef  FS_RD16
#undef  FS_RD32
#undef  FS_WR8
#undef  FS_WR16
#undef  FS_WR32
#define FS_RD8(c, off)               _dw8_rd8 (_dw8_m, (c)->fs_base + (off))
#define FS_RD16(c, off)              _dw8_rd16(_dw8_m, (c)->fs_base + (off))
#define FS_RD32(c, off)              _dw8_rd32(_dw8_m, (c)->fs_base + (off))
#define FS_WR8(c, off, v)            _dw8_wr8 (_dw8_m, (c)->fs_base + (off), (uint8_t )(v))
#define FS_WR16(c, off, v)           _dw8_wr16(_dw8_m, (c)->fs_base + (off), (uint16_t)(v))
#define FS_WR32(c, off, v)           _dw8_wr32(_dw8_m, (c)->fs_base + (off), (uint32_t)(v))
#define push32(c, v)                 _dw8_push32(_dw8_m, (c), (v))
#define pop32(c)                     _dw8_pop32(_dw8_m, (c))
#define rdf32(a)                     _dw8_rdf32(_dw8_m, (a))
#define rdf64(a)                     _dw8_rdf64(_dw8_m, (a))
#define rdi16(a)                     _dw8_rdi16(_dw8_m, (a))
#define rdi32(a)                     _dw8_rdi32(_dw8_m, (a))
#define rdi64(a)                     _dw8_rdi64(_dw8_m, (a))
#define wrf32(a, v)                  _dw8_wrf32(_dw8_m, (a), (v))
#define wrf64(a, v)                  _dw8_wrf64(_dw8_m, (a), (v))
#define wri16(a, v)                  _dw8_wri16(_dw8_m, (a), (v))
#define wri32(a, v)                  _dw8_wri32(_dw8_m, (a), (v))
#define wri64(a, v)                  _dw8_wri64(_dw8_m, (a), (v))
#define rdf80(a)                     _dw8_rdf80(_dw8_m, (a))
#define wrf80(a, v)                  _dw8_wrf80(_dw8_m, (a), (v))
#define rdss(a)                      _dw8_rdss(_dw8_m, (a))
#define rdsd(a)                      _dw8_rdsd(_dw8_m, (a))
#define rdxm(a)                      _dw8_rdxm(_dw8_m, (a))
#define wrss(a, v)                   _dw8_wrss(_dw8_m, (a), (v))
#define wrsd(a, v)                   _dw8_wrsd(_dw8_m, (a), (v))
#define wrxm(a, v)                   _dw8_wrxm(_dw8_m, (a), (v))
#define atomic_xadd32(a, v)          _dw8_atomic_xadd32(_dw8_m, (a), (v))
#define atomic_cmpxchg32(a, cmp, nv) _dw8_atomic_cmpxchg32(_dw8_m, (a), (cmp), (nv))
#define atomic_xchg32(a, v)          _dw8_atomic_xchg32(_dw8_m, (a), (v))
#define op_xlatb(c)                  _dw8_op_xlatb(_dw8_m, (c))
#define bit_string_op(c, a, i, op)   _dw8_bit_string_op(_dw8_m, (c), (a), (i), (op))
#endif /* DW8_USE_LOCAL_MEM */

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_CPU_H */
