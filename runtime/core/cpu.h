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

#include <fenv.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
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

#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
register uint8_t *dw8_x28_base __asm__("x28");
#define DW8_MEM_BASE_PTR (dw8_x28_base)
#else
#define DW8_MEM_BASE_PTR (g_dw8_mem_base)
#endif

#define DW8_PTR(a) ((void *)(DW8_MEM_BASE_PTR + (uint64_t)(uint32_t)(a)))
#ifdef DW8_DYNAMIC_IMAGE_DELTA
#define GVA(abs)   ((uint32_t)((abs) + g_image_delta))
#else
/* Launch.exe is strictly non-ASLR fixed at 0x00400000 (g_image_delta == 0) */
#define GVA(abs)   ((uint32_t)(abs))
#endif

/* ---- SSE 128-bit register union (16-byte aligned + native 128-bit SIMD vectors) ---- */
#if defined(__clang__) || defined(__GNUC__)
#define DW8_HAVE_SIMD_VEC 1
typedef float    dw8_v4f32 __attribute__((vector_size(16)));
typedef double   dw8_v2f64 __attribute__((vector_size(16)));
typedef int32_t  dw8_v4i32 __attribute__((vector_size(16)));
typedef uint32_t dw8_v4u32 __attribute__((vector_size(16)));
typedef int16_t  dw8_v8i16 __attribute__((vector_size(16)));
typedef uint16_t dw8_v8u16 __attribute__((vector_size(16)));
typedef int8_t   dw8_v16i8 __attribute__((vector_size(16)));
typedef uint8_t  dw8_v16u8 __attribute__((vector_size(16)));
typedef int64_t  dw8_v2i64 __attribute__((vector_size(16)));
typedef uint64_t dw8_v2u64 __attribute__((vector_size(16)));
#define DW8_ALIGN16 __attribute__((aligned(16)))
#define DW8_ALIGN64 __attribute__((aligned(64)))
#else
#define DW8_ALIGN16
#define DW8_ALIGN64
#endif

#if defined(__clang__)
#define AOT_MUSTTAIL __attribute__((musttail))
#else
#define AOT_MUSTTAIL
#endif

#ifndef DW8_FPU_EXT_T_DEFINED
#define DW8_FPU_EXT_T_DEFINED
#if defined(__aarch64__) || (defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ >= 113))
typedef long double dw8_fpu_ext_t;
#elif defined(__SIZEOF_FLOAT128__)
typedef __float128 dw8_fpu_ext_t;
#else
typedef long double dw8_fpu_ext_t;
#endif
#endif

#if defined(__clang__)
#define DW8_HAS_BUILTIN_SHUFFLE 1
#elif defined(__has_builtin)
#if __has_builtin(__builtin_shufflevector)
#define DW8_HAS_BUILTIN_SHUFFLE 1
#endif
#endif

typedef union DW8_ALIGN16 {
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
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v4f32 v4f32;
    dw8_v2f64 v2f64;
    dw8_v4i32 v4i32;
    dw8_v4u32 v4u32;
    dw8_v8i16 v8i16;
    dw8_v8u16 v8u16;
    dw8_v16i8 v16i8;
    dw8_v16u8 v16u8;
    dw8_v2i64 v2i64;
    dw8_v2u64 v2u64;
#endif
} XMM;

/* Function-local arithmetic EFLAGS (eliminates persistent 6-word flag spills in struct CPU) */
typedef struct {
    bool cf;
    bool zf;
    bool sf;
    bool of;
    bool pf;
    bool af;
} dw8_flags_t;

#define DW8_EFLAGS_ARITH_MASK 0x08D5u /* CF(0) | PF(2) | AF(4) | ZF(6) | SF(7) | OF(11) */

/* ---- Reentrant per-thread x86-32 CPU state (Oryon 8B-isolated GPRs, <= 512B) ---- */
typedef struct DW8_ALIGN64 {
    /* +0x00..+0x3F (64B): 8-byte union slot isolation prevents Clang SLP 64-bit
     * store coalescing -> Snapdragon Oryon Store-to-Load Forwarding stalls. */
    union { uint64_t eax_slot; uint32_t eax; };
    union { uint64_t ecx_slot; uint32_t ecx; };
    union { uint64_t edx_slot; uint32_t edx; };
    union { uint64_t ebx_slot; uint32_t ebx; };
    union { uint64_t esp_slot; uint32_t esp; };
    union { uint64_t ebp_slot; uint32_t ebp; };
    union { uint64_t esi_slot; uint32_t esi; };
    union { uint64_t edi_slot; uint32_t edi; };

    /* +0x40..+0x5F (32B): Control & lazy boundary EFLAGS / FPU / MXCSR state */
    uint32_t eip;          /* +0x40 */
    uint32_t df;           /* +0x44 */
    uint32_t eflags_cache; /* +0x48 */
    int32_t  fpu_top;      /* +0x4C */
    uint32_t fpu_sw;       /* +0x50 */
    uint32_t fs_base;      /* +0x54 */
    uint16_t fpu_cw_xor;   /* +0x58 */
    uint16_t fpu_tw;       /* +0x5A */
    uint32_t mxcsr_xor;    /* +0x5C */

    /* +0x60..+0x9F (64B): Embedded x87 64-bit register stack (end of 160B crash-view prefix) */
    union {
        double st[8];
        double fpu_st[8];
    };

    /* +0xA0..+0x11F (128B, 16B-aligned): SSE XMM0..XMM7 */
    XMM xmm[8];

    /* +0x120..+0x1DF (192B): Embedded strict-mode 128-bit x87 shadow stack (zero detached TLS) */
    DW8_ALIGN16 dw8_fpu_ext_t fpu_ext[8];
    uint64_t fpu_shadow_bits[8];

    /* +0x1E0..+0x1EF (16B): Segment selectors */
    uint16_t cs, ds, es, fs, gs, ss;
    uint32_t _pad_seg;
} CPU;

#ifdef __cplusplus
static_assert(sizeof(XMM) == 16, "XMM must be 16 bytes");
static_assert(offsetof(CPU, ecx) - offsetof(CPU, eax) == 8, "GPRs must be 8-byte isolated");
static_assert(offsetof(CPU, edi) - offsetof(CPU, eax) == 56, "8 GPRs must span 64 bytes");
static_assert((offsetof(CPU, xmm) & 15u) == 0u, "CPU::xmm must be 16-byte aligned");
static_assert(sizeof(CPU) <= 512, "CPU struct bloated beyond 512 bytes");
#else
_Static_assert(sizeof(XMM) == 16, "XMM must be 16 bytes");
_Static_assert(offsetof(CPU, ecx) - offsetof(CPU, eax) == 8, "GPRs must be 8-byte isolated");
_Static_assert(offsetof(CPU, edi) - offsetof(CPU, eax) == 56, "8 GPRs must span 64 bytes");
_Static_assert((offsetof(CPU, xmm) & 15u) == 0u, "CPU.xmm must be 16-byte aligned");
_Static_assert(sizeof(CPU) <= 512, "CPU struct bloated beyond 512 bytes");
#endif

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

/* ---- LOCK-prefixed atomics (sequentially consistent + ARM64 unaligned SIGBUS guard) ---- */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern uint8_t g_dw8_unaligned_atomic_locks[64];
#endif
static inline uint8_t *dw8_unaligned_lock_slot(uint32_t a) {
    static uint8_t s_fallback_locks[64];
#if defined(__GNUC__) || defined(__clang__)
    uint8_t *tbl = g_dw8_unaligned_atomic_locks ? g_dw8_unaligned_atomic_locks : s_fallback_locks;
#else
    uint8_t *tbl = s_fallback_locks;
#endif
    return &tbl[(a >> 6) & 63u];
}
static inline void dw8_unaligned_lock_acquire(uint32_t a) {
    uint8_t *lk = dw8_unaligned_lock_slot(a);
    while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__) || defined(__arm__)
        __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause" ::: "memory");
#endif
    }
}
static inline void dw8_unaligned_lock_release(uint32_t a) {
    __atomic_store_n(dw8_unaligned_lock_slot(a), 0u, __ATOMIC_RELEASE);
}

#ifndef DW8_PTR_M
#define DW8_PTR_M(m, a) ((void *)((m) + (uint64_t)(uint32_t)(a)))
#endif

static inline uint8_t _dw8_atomic_xadd8(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    return __atomic_fetch_add((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline uint8_t _dw8_atomic_cmpxchg8(uint8_t * __restrict m, uint32_t a, uint8_t cmp, uint8_t nv) {
    uint8_t expected = cmp;
    __atomic_compare_exchange_n((uint8_t *)DW8_PTR_M(m, a), &expected, nv, 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline uint8_t _dw8_atomic_xchg8(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    return __atomic_exchange_n((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline uint8_t _dw8_atomic_and8(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    return __atomic_fetch_and((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline uint8_t _dw8_atomic_or8(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    return __atomic_fetch_or((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}
static inline uint8_t _dw8_atomic_xor8(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    return __atomic_fetch_xor((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST);
}

#define DW8_DEF_ALIGNED_ATOMIC_RMW(SZ, T, ALIGN_MASK) \
static inline T _dw8_atomic_xadd##SZ(uint8_t * __restrict m, uint32_t a, T v) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        return __atomic_fetch_add((T *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST); \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv, newv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    newv = (T)(oldv + v); memcpy(DW8_PTR_M(m, a), &newv, sizeof(T)); \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
} \
static inline T _dw8_atomic_cmpxchg##SZ(uint8_t * __restrict m, uint32_t a, T cmp, T nv) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        T expected = cmp; \
        __atomic_compare_exchange_n((T *)DW8_PTR_M(m, a), &expected, nv, 0, \
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
        return expected; \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    if (oldv == cmp) { memcpy(DW8_PTR_M(m, a), &nv, sizeof(T)); } \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
} \
static inline T _dw8_atomic_xchg##SZ(uint8_t * __restrict m, uint32_t a, T v) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        return __atomic_exchange_n((T *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST); \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    memcpy(DW8_PTR_M(m, a), &v, sizeof(T)); \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
}

#define DW8_DEF_ALIGNED_ATOMIC_BITOP(SZ, T, ALIGN_MASK) \
static inline T _dw8_atomic_and##SZ(uint8_t * __restrict m, uint32_t a, T v) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        return __atomic_fetch_and((T *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST); \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv, newv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    newv = (T)(oldv & v); memcpy(DW8_PTR_M(m, a), &newv, sizeof(T)); \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
} \
static inline T _dw8_atomic_or##SZ(uint8_t * __restrict m, uint32_t a, T v) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        return __atomic_fetch_or((T *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST); \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv, newv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    newv = (T)(oldv | v); memcpy(DW8_PTR_M(m, a), &newv, sizeof(T)); \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
} \
static inline T _dw8_atomic_xor##SZ(uint8_t * __restrict m, uint32_t a, T v) { \
    if (DW8_LIKELY((a & (ALIGN_MASK)) == 0u)) { \
        return __atomic_fetch_xor((T *)DW8_PTR_M(m, a), v, __ATOMIC_SEQ_CST); \
    } \
    dw8_unaligned_lock_acquire(a); \
    T oldv, newv; memcpy(&oldv, DW8_PTR_M(m, a), sizeof(T)); \
    newv = (T)(oldv ^ v); memcpy(DW8_PTR_M(m, a), &newv, sizeof(T)); \
    __atomic_thread_fence(__ATOMIC_SEQ_CST); \
    dw8_unaligned_lock_release(a); \
    return oldv; \
}

DW8_DEF_ALIGNED_ATOMIC_RMW(16, uint16_t, 1u)
DW8_DEF_ALIGNED_ATOMIC_BITOP(16, uint16_t, 1u)
DW8_DEF_ALIGNED_ATOMIC_RMW(32, uint32_t, 3u)
DW8_DEF_ALIGNED_ATOMIC_BITOP(32, uint32_t, 3u)
DW8_DEF_ALIGNED_ATOMIC_RMW(64, uint64_t, 7u)

static inline uint8_t  atomic_xadd8   (uint32_t a, uint8_t v)             { return _dw8_atomic_xadd8(DW8_MEM_BASE_PTR, a, v); }
static inline uint8_t  atomic_cmpxchg8(uint32_t a, uint8_t cmp, uint8_t nv){ return _dw8_atomic_cmpxchg8(DW8_MEM_BASE_PTR, a, cmp, nv); }
static inline uint8_t  atomic_xchg8   (uint32_t a, uint8_t v)             { return _dw8_atomic_xchg8(DW8_MEM_BASE_PTR, a, v); }
static inline uint8_t  atomic_and8    (uint32_t a, uint8_t v)             { return _dw8_atomic_and8(DW8_MEM_BASE_PTR, a, v); }
static inline uint8_t  atomic_or8     (uint32_t a, uint8_t v)             { return _dw8_atomic_or8(DW8_MEM_BASE_PTR, a, v); }
static inline uint8_t  atomic_xor8    (uint32_t a, uint8_t v)             { return _dw8_atomic_xor8(DW8_MEM_BASE_PTR, a, v); }

static inline uint16_t atomic_xadd16   (uint32_t a, uint16_t v)               { return _dw8_atomic_xadd16(DW8_MEM_BASE_PTR, a, v); }
static inline uint16_t atomic_cmpxchg16(uint32_t a, uint16_t cmp, uint16_t nv){ return _dw8_atomic_cmpxchg16(DW8_MEM_BASE_PTR, a, cmp, nv); }
static inline uint16_t atomic_xchg16   (uint32_t a, uint16_t v)               { return _dw8_atomic_xchg16(DW8_MEM_BASE_PTR, a, v); }
static inline uint16_t atomic_and16    (uint32_t a, uint16_t v)               { return _dw8_atomic_and16(DW8_MEM_BASE_PTR, a, v); }
static inline uint16_t atomic_or16     (uint32_t a, uint16_t v)               { return _dw8_atomic_or16(DW8_MEM_BASE_PTR, a, v); }
static inline uint16_t atomic_xor16    (uint32_t a, uint16_t v)               { return _dw8_atomic_xor16(DW8_MEM_BASE_PTR, a, v); }

static inline uint32_t atomic_xadd32   (uint32_t a, uint32_t v)               { return _dw8_atomic_xadd32(DW8_MEM_BASE_PTR, a, v); }
static inline uint32_t atomic_cmpxchg32(uint32_t a, uint32_t cmp, uint32_t nv){ return _dw8_atomic_cmpxchg32(DW8_MEM_BASE_PTR, a, cmp, nv); }
static inline uint32_t atomic_xchg32   (uint32_t a, uint32_t v)               { return _dw8_atomic_xchg32(DW8_MEM_BASE_PTR, a, v); }
static inline uint32_t atomic_and32    (uint32_t a, uint32_t v)               { return _dw8_atomic_and32(DW8_MEM_BASE_PTR, a, v); }
static inline uint32_t atomic_or32     (uint32_t a, uint32_t v)               { return _dw8_atomic_or32(DW8_MEM_BASE_PTR, a, v); }
static inline uint32_t atomic_xor32    (uint32_t a, uint32_t v)               { return _dw8_atomic_xor32(DW8_MEM_BASE_PTR, a, v); }

static inline uint64_t atomic_xadd64   (uint32_t a, uint64_t v)               { return _dw8_atomic_xadd64(DW8_MEM_BASE_PTR, a, v); }
static inline uint64_t atomic_cmpxchg64(uint32_t a, uint64_t cmp, uint64_t nv){ return _dw8_atomic_cmpxchg64(DW8_MEM_BASE_PTR, a, cmp, nv); }
static inline uint64_t atomic_xchg64   (uint32_t a, uint64_t v)               { return _dw8_atomic_xchg64(DW8_MEM_BASE_PTR, a, v); }

/* ---- EFLAGS (function-local dw8_flags_t + lazy boundary pack/unpack) ---- */
static inline uint32_t dw8_flags_pack_arith(const dw8_flags_t * __restrict fl) {
    return ((uint32_t)fl->cf) |
           ((uint32_t)fl->pf << 2) |
           ((uint32_t)fl->af << 4) |
           ((uint32_t)fl->zf << 6) |
           ((uint32_t)fl->sf << 7) |
           ((uint32_t)fl->of << 11);
}
static inline void dw8_flags_unpack_arith(dw8_flags_t * __restrict fl, uint32_t v) {
    fl->cf = (v & 1u) != 0u;
    fl->pf = ((v >> 2) & 1u) != 0u;
    fl->af = ((v >> 4) & 1u) != 0u;
    fl->zf = ((v >> 6) & 1u) != 0u;
    fl->sf = ((v >> 7) & 1u) != 0u;
    fl->of = ((v >> 11) & 1u) != 0u;
}
static inline void dw8_flags_pack_to_cpu(CPU * __restrict c, const dw8_flags_t * __restrict fl) {
    c->eflags_cache = dw8_flags_pack_arith(fl);
}
static inline void dw8_flags_unpack_from_cpu(const CPU * __restrict c, dw8_flags_t * __restrict fl) {
    dw8_flags_unpack_arith(fl, c->eflags_cache);
}
static inline uint32_t eflags_pack(const CPU * __restrict c) {
    return 0x202u | (c->eflags_cache & DW8_EFLAGS_ARITH_MASK) | ((c->df & 1u) << 10);
}
static inline void eflags_unpack(CPU * __restrict c, uint32_t v) {
    c->eflags_cache = v & DW8_EFLAGS_ARITH_MASK;
    c->df = (v >> 10) & 1u;
}
static inline uint32_t eflags_pack_fl(const CPU * __restrict c, const dw8_flags_t * __restrict fl) {
    return 0x202u | dw8_flags_pack_arith(fl) | ((c->df & 1u) << 10);
}
static inline void eflags_unpack_fl(CPU * __restrict c, dw8_flags_t * __restrict fl, uint32_t v) {
    dw8_flags_unpack_arith(fl, v);
    c->eflags_cache = v & DW8_EFLAGS_ARITH_MASK;
    c->df = (v >> 10) & 1u;
}

/* ---- Stack ---- */
#ifndef STACK_BASE
#define STACK_BASE(c) 0u
#endif
static inline void push32(CPU * __restrict c, uint32_t v) { c->esp -= 4; wr32(STACK_BASE(c) + c->esp, v); }
static inline uint32_t pop32(CPU * __restrict c) { uint32_t v = rd32(STACK_BASE(c) + c->esp); c->esp += 4; return v; }

/* ---- Flag helpers (operating on function-local dw8_flags_t *fl) ---- */
static inline bool parity8(uint8_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (__builtin_parity((unsigned)v) ^ 1u) != 0u;
#else
    v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return ((~v) & 1u) != 0u;
#endif
}
static inline void flags_logic32(dw8_flags_t * __restrict fl, uint32_t r) {
    fl->cf = false; fl->of = false; fl->af = false;
    fl->sf = (r >> 31) != 0u; fl->zf = (r == 0u); fl->pf = parity8((uint8_t)r);
}
static inline void flags_logic8(dw8_flags_t * __restrict fl, uint8_t r) {
    fl->cf = false; fl->of = false; fl->af = false;
    fl->sf = ((r >> 7) & 1u) != 0u; fl->zf = (r == 0u); fl->pf = parity8(r);
}
static inline uint32_t flags_sub32(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    fl->cf = (a < b); fl->zf = (r == 0u); fl->sf = (r >> 31) != 0u;
    fl->of = ((((a ^ b) & (a ^ r)) >> 31) & 1u) != 0u; fl->af = (((a ^ b ^ r) >> 4) & 1u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add32(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    fl->cf = (r < a); fl->zf = (r == 0u); fl->sf = (r >> 31) != 0u;
    fl->of = (((~(a ^ b) & (a ^ r)) >> 31) & 1u) != 0u; fl->af = (((a ^ b ^ r) >> 4) & 1u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_inc32(dw8_flags_t * __restrict fl, uint32_t a) {
    bool keepcf = fl->cf; uint32_t r = flags_add32(fl, a, 1u); fl->cf = keepcf; return r;
}
static inline uint32_t flags_dec32(dw8_flags_t * __restrict fl, uint32_t a) {
    bool keepcf = fl->cf; uint32_t r = flags_sub32(fl, a, 1u); fl->cf = keepcf; return r;
}

static inline uint32_t mask_sz(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t sign_sz(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }

static inline uint32_t flags_sub(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a - b) & m;
    fl->cf = (a < b); fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = (((a ^ b) & (a ^ r)) & s) != 0u; fl->af = ((a ^ b ^ r) & 0x10u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a + b) & m;
    fl->cf = (r < a); fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = ((~(a ^ b) & (a ^ r)) & s) != 0u; fl->af = ((a ^ b ^ r) & 0x10u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_logicz(dw8_flags_t * __restrict fl, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); r &= m;
    fl->cf = false; fl->of = false; fl->af = false; fl->sf = (r & s) != 0u; fl->zf = (r == 0u);
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_incs(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    bool keep = fl->cf; uint32_t r = flags_add(fl, a, 1u, sz); fl->cf = keep; return r;
}
static inline uint32_t flags_decs(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    bool keep = fl->cf; uint32_t r = flags_sub(fl, a, 1u, sz); fl->cf = keep; return r;
}

/* ---- Minimal / partial-liveness flag helpers (no parity8 / AF overhead) ---- */
static inline uint32_t flags_logic_zf(dw8_flags_t * __restrict fl, uint32_t r, int sz) {
    r &= mask_sz(sz);
    fl->zf = (r == 0u);
    return r;
}
static inline uint32_t flags_logic_cf_zf(dw8_flags_t * __restrict fl, uint32_t r, int sz) {
    r &= mask_sz(sz);
    fl->cf = false; fl->zf = (r == 0u);
    return r;
}
static inline uint32_t flags_logic_zsf(dw8_flags_t * __restrict fl, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    fl->cf = false; fl->of = false; fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    return r;
}
static inline uint32_t flags_sub_zf(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    fl->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_cf_zf(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    fl->cf = (a < b);
    fl->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_no_pf(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a - b) & m;
    fl->cf = (a < b); fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = (((a ^ b) & (a ^ r)) & s) != 0u;
    return r;
}
static inline uint32_t flags_add_zf(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    uint32_t r = (a + b) & m;
    fl->zf = (r == 0u);
    return r;
}
static inline uint32_t flags_add_no_pf(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a + b) & m;
    fl->cf = (r < a); fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = ((~(a ^ b) & (a ^ r)) & s) != 0u;
    return r;
}
static inline uint32_t flags_inc_no_pf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    uint32_t r = (a + 1u) & m;
    fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = (r == s);
    return r;
}
static inline uint32_t flags_dec_no_pf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m;
    uint32_t r = (a - 1u) & m;
    fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = (a == s);
    return r;
}
static inline uint32_t flags_inc_zf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    fl->zf = (r == 0u);
    return r;
}
static inline uint32_t flags_dec_zf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    fl->zf = (r == 0u);
    return r;
}
static inline uint32_t flags_inc_sf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    fl->sf = (r & sign_sz(sz)) != 0u;
    return r;
}
static inline uint32_t flags_dec_sf(dw8_flags_t * __restrict fl, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    fl->sf = (r & sign_sz(sz)) != 0u;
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
static inline uint32_t flags_adc(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), cin = fl->cf ? 1u : 0u;
    a &= m; b &= m; uint64_t full = (uint64_t)a + b + cin; uint32_t r = (uint32_t)full & m;
    fl->cf = ((full >> (sz * 8)) & 1u) != 0u; fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = ((~(a ^ b) & (a ^ r)) & s) != 0u; fl->af = ((a ^ b ^ r) & 0x10u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_sbb(dw8_flags_t * __restrict fl, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), bin = fl->cf ? 1u : 0u;
    a &= m; b &= m; uint64_t full = (uint64_t)a - b - bin; uint32_t r = (uint32_t)full & m;
    fl->cf = ((full >> (sz * 8)) & 1u) != 0u; fl->zf = (r == 0u); fl->sf = (r & s) != 0u;
    fl->of = (((a ^ b) & (a ^ r)) & s) != 0u; fl->af = ((a ^ b ^ r) & 0x10u) != 0u;
    fl->pf = parity8((uint8_t)r); return r;
}

/* ---- Shifts & rotates ---- */
static inline uint32_t op_shl(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); cnt &= 31u; if (!cnt) return v & m;
    fl->cf = ((v >> (sz * 8 - (int)cnt)) & 1u) != 0u; uint32_t r = (v << cnt) & m;
    fl->zf = (r == 0u); fl->sf = (r & sign_sz(sz)) != 0u; fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shr(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); v &= m; cnt &= 31u; if (!cnt) return v;
    fl->cf = ((v >> (cnt - 1u)) & 1u) != 0u; uint32_t r = v >> cnt;
    fl->zf = (r == 0u); fl->sf = (r & sign_sz(sz)) != 0u; fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_sar(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t ext = (v & s) ? (m << (sz * 8 - (int)cnt)) & m : 0u;
    fl->cf = ((v >> (cnt - 1u)) & 1u) != 0u; uint32_t r = ((v >> cnt) | ext) & m;
    fl->zf = (r == 0u); fl->sf = (r & s) != 0u; fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_rol(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31u; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v << cnt) | (v >> (w - (int)cnt))) & m;
    uint32_t cf = r & 1u;
    fl->cf = (cf != 0u); fl->of = ((((r >> (w - 1)) & 1u) ^ cf) != 0u); return r;
}
static inline uint32_t op_ror(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31u; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v >> cnt) | (v << (w - (int)cnt))) & m;
    fl->cf = ((r >> (w - 1)) & 1u) != 0u;
    fl->of = ((((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u)) != 0u); return r;
}
static inline uint32_t op_bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}
static inline uint32_t op_shld(dw8_flags_t * __restrict fl, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d << cnt) | (s >> (w - (int)cnt))) & m;
    fl->cf = ((d >> (w - (int)cnt)) & 1u) != 0u;
    fl->zf = (r == 0u); fl->sf = (r & sign_sz(sz)) != 0u; fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shrd(dw8_flags_t * __restrict fl, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d >> cnt) | (s << (w - (int)cnt))) & m;
    fl->cf = ((d >> (cnt - 1u)) & 1u) != 0u;
    fl->zf = (r == 0u); fl->sf = (r & sign_sz(sz)) != 0u; fl->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_bsf(dw8_flags_t * __restrict fl, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    fl->zf = (s == 0u);
    if (s == 0u) return d;
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8;
    for (i = 0; i < n; i++) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bsr(dw8_flags_t * __restrict fl, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    fl->zf = (s == 0u);
    if (s == 0u) return d;
#if defined(__GNUC__) || defined(__clang__)
    return 31u - (uint32_t)__builtin_clz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8;
    for (i = n; i-- > 0; ) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bittest(dw8_flags_t * __restrict fl, uint32_t d, uint32_t bit, int sz, int op) {
    uint32_t mask = 1u << (bit & ((uint32_t)sz * 8u - 1u));
    fl->cf = (d & mask) != 0u;
    switch (op) {
        case 1: return d | mask;
        case 2: return d & ~mask;
        case 3: return d ^ mask;
        default: return d;
    }
}
static inline uint32_t op_rcl(dw8_flags_t * __restrict fl, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u, i;
    uint32_t mask = (n == 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1u); if (cnt == 0u) return d;
    uint32_t cf = fl->cf ? 1u : 0u;
    for (i = 0; i < cnt; i++) {
        uint32_t top = (d >> (n - 1u)) & 1u;
        d = ((d << 1) | cf) & mask; cf = top;
    }
    fl->cf = (cf != 0u);
    if (cnt == 1u) fl->of = ((((d >> (n - 1u)) & 1u) ^ cf) != 0u);
    return d;
}
static inline uint32_t op_rcr(dw8_flags_t * __restrict fl, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u, i;
    uint32_t mask = (n == 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1u); if (cnt == 0u) return d;
    uint32_t cf = fl->cf ? 1u : 0u;
    if (cnt == 1u) {
        uint32_t preview = ((d >> 1) | (cf << (n - 1u))) & mask;
        fl->of = ((((preview >> (n - 1u)) & 1u) ^ ((preview >> (n - 2u)) & 1u)) != 0u);
    }
    for (i = 0; i < cnt; i++) {
        uint32_t bot = d & 1u;
        d = ((d >> 1) | (cf << (n - 1u))) & mask; cf = bot;
    }
    fl->cf = (cf != 0u);
    return d;
}
static inline uint32_t shr32(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt) { return op_shr(fl, v, cnt, 4); }
static inline uint32_t shl32(dw8_flags_t * __restrict fl, uint32_t v, uint32_t cnt) { return op_shl(fl, v, cnt, 4); }
static inline uint8_t  shr8 (dw8_flags_t * __restrict fl, uint8_t  v, uint32_t cnt) { return (uint8_t)op_shr(fl, v, cnt, 1); }

/* ---- x87 FPU ---- */
static inline uint16_t cpu_get_fcw(const CPU *c) {
    return (uint16_t)(c->fpu_cw_xor ^ 0x027Fu);
}
static inline void cpu_set_fcw(CPU *c, uint16_t cw) {
    c->fpu_cw_xor = (uint16_t)(cw ^ 0x027Fu);
}
static inline double fpu_rndint(const CPU *c, double v) {
    switch ((cpu_get_fcw(c) >> 10) & 3u) {
        case 1u:  return floor(v);
        case 2u:  return ceil(v);
        case 3u:  return trunc(v);
        default:  return nearbyint(v);
    }
}
static inline int16_t fpu_clamp_i16(double r) {
    if (!(r >= -32768.0 && r <= 32767.0)) return (int16_t)-32768;
    return (int16_t)r;
}
static inline int32_t fpu_clamp_i32(double r) {
    if (!(r >= -2147483648.0 && r <= 2147483647.0)) return (int32_t)0x80000000u;
    return (int32_t)r;
}
static inline int64_t fpu_clamp_i64(double r) {
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) {
        return (int64_t)0x8000000000000000ULL;
    }
    return (int64_t)r;
}
static inline int16_t fpu_to_i16(const CPU *c, double v) { return fpu_clamp_i16(fpu_rndint(c, v)); }
static inline int32_t fpu_to_i32(const CPU *c, double v) { return fpu_clamp_i32(fpu_rndint(c, v)); }
static inline int64_t fpu_to_i64(const CPU *c, double v) { return fpu_clamp_i64(fpu_rndint(c, v)); }

static inline void   fpush(CPU * __restrict c, double v) {
    c->fpu_top = (c->fpu_top - 1) & 7;
    c->st[c->fpu_top] = v;
    c->fpu_sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
}
static inline double fpop(CPU * __restrict c) {
    double v = c->st[c->fpu_top];
    c->fpu_top = (c->fpu_top + 1) & 7;
    c->fpu_sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    return v;
}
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
static inline void   wri16_c(const CPU *c, uint32_t a, double v) { int16_t i = fpu_to_i16(c, v); memcpy(DW8_PTR(a), &i, 2); }
static inline void   wri32_c(const CPU *c, uint32_t a, double v) { int32_t i = fpu_to_i32(c, v); memcpy(DW8_PTR(a), &i, 4); }
static inline void   wri64_c(const CPU *c, uint32_t a, double v) { int64_t i = fpu_to_i64(c, v); memcpy(DW8_PTR(a), &i, 8); }
static inline void   wri16_trunc(uint32_t a, double v) { int16_t i = fpu_clamp_i16(trunc(v)); memcpy(DW8_PTR(a), &i, 2); }
static inline void   wri32_trunc(uint32_t a, double v) { int32_t i = fpu_clamp_i32(trunc(v)); memcpy(DW8_PTR(a), &i, 4); }
static inline void   wri64_trunc(uint32_t a, double v) { int64_t i = fpu_clamp_i64(trunc(v)); memcpy(DW8_PTR(a), &i, 8); }

static inline void fcompare(CPU * __restrict c, double a, double b) {
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if      (a > b)  { /* 000 */ }
    else if (a < b)  sw |= 0x0100u;
    else if (a == b) sw |= 0x4000u;
    else             sw |= 0x4500u;
    c->fpu_sw = sw;
}
static inline void fcompare_eflags(dw8_flags_t * __restrict fl, double a, double b) {
    fl->of = false; fl->sf = false; fl->af = false;
    if      (a > b)  { fl->zf = false; fl->pf = false; fl->cf = false; }
    else if (a < b)  { fl->zf = false; fl->pf = false; fl->cf = true; }
    else if (a == b) { fl->zf = true;  fl->pf = false; fl->cf = false; }
    else             { fl->zf = true;  fl->pf = true;  fl->cf = true; }
}
/* ---- x87 exception flags (T6) ----
 * Bits 0-5 of fpu_sw mirror the 8087 status word: IE DE ZE OE UE PE.
 * The double model cannot reproduce 80-bit intermediate precision, so PE is
 * never raised and UE is approximated by a denormal result; IE/DE/OE are
 * exact for the values this model can represent. fnstsw reports fpu_sw
 * directly; fnclex/fclex clear bits 0-5 only (C0/C2/C3 survive). */
#define FPU_EXC_IE 0x0001u
#define FPU_EXC_DE 0x0002u
#define FPU_EXC_ZE 0x0004u
#define FPU_EXC_OE 0x0008u
#define FPU_EXC_UE 0x0010u
#define FPU_EXC_PE 0x0020u
#define FPU_EXC_ALL 0x003Fu

static inline void fpu_raise(CPU *c, uint32_t mask) { c->fpu_sw |= mask; }
static inline void fpu_clear_exc(CPU *c) { c->fpu_sw &= ~FPU_EXC_ALL; }
static inline int fpu_is_denormal(double v) {
    return v != 0.0 && fabs(v) < 2.2250738585072014e-308; /* DBL_MIN */
}
static inline double fpu_binop(CPU *c, double a, double b, char op) {
    double r;
#if defined(__aarch64__) || (defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ >= 113))
    typedef long double _dw8_ext_t;
#elif defined(__SIZEOF_FLOAT128__)
    typedef __float128 _dw8_ext_t;
#else
    typedef long double _dw8_ext_t;
#endif
    switch (op) {
        case '+': r = a + b; break;
        case '-': r = a - b; break;
        case '*': r = a * b; break;
        default:  r = a / b; break;
    }
    if (op == '/' && b == 0.0) {
        fpu_raise(c, (a == 0.0 || isnan(a)) ? FPU_EXC_IE : FPU_EXC_ZE);
    } else if (isnan(r)) {
        fpu_raise(c, FPU_EXC_IE);
    } else if (isinf(r)) {
        if (!isinf(a) && !isinf(b)) {
            fpu_raise(c, FPU_EXC_OE | FPU_EXC_PE);
        }
    } else {
        if (fpu_is_denormal(r) ||
            (r == 0.0 && a != 0.0 && ((op == '*' && b != 0.0) || (op == '/' && !isinf(b))))) {
            fpu_raise(c, FPU_EXC_UE | (fpu_is_denormal(r) ? FPU_EXC_DE : 0u));
        }
        /* Exact inexact (PE) check via 128-bit binary128 intermediate */
        _dw8_ext_t ea = (_dw8_ext_t)a;
        _dw8_ext_t eb = (_dw8_ext_t)b;
        if (op == '+') {
            if ((_dw8_ext_t)r != (ea + eb)) fpu_raise(c, FPU_EXC_PE);
        } else if (op == '-') {
            if ((_dw8_ext_t)r != (ea - eb)) fpu_raise(c, FPU_EXC_PE);
        } else if (op == '*') {
            if ((_dw8_ext_t)r != (ea * eb)) fpu_raise(c, FPU_EXC_PE);
        } else if (b != 0.0) {
            if ((_dw8_ext_t)r * eb != ea) fpu_raise(c, FPU_EXC_PE);
        }
    }
    if (fpu_is_denormal(a) || fpu_is_denormal(b)) fpu_raise(c, FPU_EXC_DE);
    return r;
}
static inline double fpu_sqrt(CPU *c, double a) {
    double r = sqrt(a);
    if (isnan(r)) {
        fpu_raise(c, FPU_EXC_IE);    /* sqrt(NaN), sqrt(-x) */
    } else {
        if (fpu_is_denormal(r)) fpu_raise(c, FPU_EXC_DE | FPU_EXC_UE);
        else if (fpu_is_denormal(a)) fpu_raise(c, FPU_EXC_DE);
        if (isfinite(r) && (long double)r * (long double)r != (long double)a) {
            fpu_raise(c, FPU_EXC_PE);
        }
    }
    return r;
}
/* fcom raises IE on an unordered compare (QNaN operand); fucom does not. */
static inline void fcompare_strict(CPU *c, double a, double b) {
    fcompare(c, a, b);
    if (isnan(a) || isnan(b)) fpu_raise(c, FPU_EXC_IE);
}

static inline void do_sahf(dw8_flags_t * __restrict fl, uint8_t ah) {
    fl->cf = (ah & 1u) != 0u; fl->pf = ((ah >> 2) & 1u) != 0u; fl->af = ((ah >> 4) & 1u) != 0u;
    fl->zf = ((ah >> 6) & 1u) != 0u; fl->sf = ((ah >> 7) & 1u) != 0u;
}

/* ---- SSE / SSE2 / SSE3 ---- */
#define DW8_MXCSR_DEFAULT     0x1F80u
#define DW8_MXCSR_VALID_MASK  0xFFFFu
#define DW8_MXCSR_RC_MASK     0x6000u
#define DW8_MXCSR_DAZ_BIT     0x0040u
#define DW8_MXCSR_FTZ_BIT     0x8000u
#define DW8_MXCSR_FTZ_DAZ     (DW8_MXCSR_FTZ_BIT | DW8_MXCSR_DAZ_BIT)

static inline uint32_t cpu_get_mxcsr(const CPU *c) {
    return (c->mxcsr_xor ^ DW8_MXCSR_DEFAULT) & DW8_MXCSR_VALID_MASK;
}

static inline void cpu_set_mxcsr(CPU *c, uint32_t val) {
    uint32_t clean = val & DW8_MXCSR_VALID_MASK;
    c->mxcsr_xor = clean ^ DW8_MXCSR_DEFAULT;
}

static inline int dw8_mxcsr_sync_host_enabled(void) {
    const char *e = getenv("DW8_MXCSR_SYNC_HOST");
    if (e && (e[0] == '0' || e[0] == 'f' || e[0] == 'F')) {
        return 0;
    }
    return 1;
}

static inline void dw8_mxcsr_sync_host_fp(uint32_t clean_mxcsr) {
    switch ((clean_mxcsr >> 13) & 3u) {
        case 1u:  (void)fesetround(FE_DOWNWARD);   break;
        case 2u:  (void)fesetround(FE_UPWARD);     break;
        case 3u:  (void)fesetround(FE_TOWARDZERO); break;
        default:  (void)fesetround(FE_TONEAREST);  break;
    }
#if defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (clean_mxcsr & DW8_MXCSR_FTZ_DAZ) {
        fpcr |= (1ULL << 24);  /* FPCR.FZ */
    } else {
        fpcr &= ~(1ULL << 24);
    }
    __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
#elif defined(__x86_64__) || defined(__i386__)
    uint32_t hmx = 0;
    __asm__ volatile("stmxcsr %0" : "=m"(hmx));
    /* Sync RC (bits 13..14) + FTZ (bit 15) + DAZ (bit 6); keep host FP traps masked (0x1F80u). */
    hmx = (hmx & ~0xE040u) | (clean_mxcsr & 0xE040u) | 0x1F80u;
    __asm__ volatile("ldmxcsr %0" :: "m"(hmx));
#endif
}

static inline uint32_t op_stmxcsr(const CPU *c) {
    return cpu_get_mxcsr(c);
}

static inline void op_ldmxcsr(CPU *c, uint32_t val) {
    cpu_set_mxcsr(c, val);
    if (dw8_mxcsr_sync_host_enabled()) {
        dw8_mxcsr_sync_host_fp(cpu_get_mxcsr(c));
    }
}

static inline float  rdss(uint32_t a) { float  f; memcpy(&f, DW8_PTR(a), 4); return f; }
static inline double rdsd(uint32_t a) { double d; memcpy(&d, DW8_PTR(a), 8); return d; }
static inline XMM    rdxm(uint32_t a) { XMM x;    memcpy(&x, DW8_PTR(a), 16); return x; }
static inline void   wrss(uint32_t a, float  v) { memcpy(DW8_PTR(a), &v, 4); }
static inline void   wrsd(uint32_t a, double v) { memcpy(DW8_PTR(a), &v, 8); }
static inline void   wrxm(uint32_t a, XMM    v) { memcpy(DW8_PTR(a), &v, 16); }

static inline void sse_load_ss(XMM *d, float  v) { d->u64[0] = 0; d->u64[1] = 0; d->f32[0] = v; }
static inline void sse_load_sd(XMM *d, double v) { d->u64[0] = 0; d->u64[1] = 0; d->f64[0] = v; }

static inline void sse_compare(dw8_flags_t * __restrict fl, double a, double b) {
    fl->of = false; fl->sf = false; fl->af = false;
    if (a != a || b != b) { fl->zf = true; fl->pf = true; fl->cf = true; }
    else                  { fl->zf = (a == b); fl->pf = false; fl->cf = (a < b); }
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
#if defined(DW8_HAVE_SIMD_VEC) && defined(DW8_HAS_BUILTIN_SHUFFLE)
    dw8_v4f32 ev = __builtin_shufflevector(d->v4f32, s.v4f32, 0, 2, 4, 6);
    dw8_v4f32 od = __builtin_shufflevector(d->v4f32, s.v4f32, 1, 3, 5, 7);
    d->v4f32 = ev + od;
#else
    XMM r;
    r.f32[0] = d->f32[0] + d->f32[1];
    r.f32[1] = d->f32[2] + d->f32[3];
    r.f32[2] = s.f32[0] + s.f32[1];
    r.f32[3] = s.f32[2] + s.f32[3];
    *d = r;
#endif
}

static inline void sse_movlhps(XMM *d, XMM s) {
    d->u64[1] = s.u64[0];
}

static inline void sse_pmaxsw(XMM *d, XMM s) {
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v8u16 m = (dw8_v8u16)(d->v8i16 > s.v8i16);
    d->v8u16 = (d->v8u16 & m) | (s.v8u16 & ~m);
#else
    for (int i = 0; i < 8; i++) {
        d->i16[i] = (d->i16[i] > s.i16[i]) ? d->i16[i] : s.i16[i];
    }
#endif
}

/* Exact x86 MINPS/MAXPS/MINPD/MAXPD SIMD helpers: (d op s) ? d : s (preserves 2nd operand on NaN or +/-0 tie) */
static inline XMM sse_vec_minps(XMM d, XMM s) {
    XMM r;
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v4u32 m = (dw8_v4u32)(d.v4f32 < s.v4f32);
    r.v4u32 = (d.v4u32 & m) | (s.v4u32 & ~m);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sse_minf(d.f32[i], s.f32[i]);
#endif
    return r;
}

static inline XMM sse_vec_maxps(XMM d, XMM s) {
    XMM r;
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v4u32 m = (dw8_v4u32)(d.v4f32 > s.v4f32);
    r.v4u32 = (d.v4u32 & m) | (s.v4u32 & ~m);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sse_maxf(d.f32[i], s.f32[i]);
#endif
    return r;
}

static inline XMM sse_vec_minpd(XMM d, XMM s) {
    XMM r;
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v2u64 m = (dw8_v2u64)(d.v2f64 < s.v2f64);
    r.v2u64 = (d.v2u64 & m) | (s.v2u64 & ~m);
#else
    for (int i = 0; i < 2; ++i) r.f64[i] = sse_mind(d.f64[i], s.f64[i]);
#endif
    return r;
}

static inline XMM sse_vec_maxpd(XMM d, XMM s) {
    XMM r;
#ifdef DW8_HAVE_SIMD_VEC
    dw8_v2u64 m = (dw8_v2u64)(d.v2f64 > s.v2f64);
    r.v2u64 = (d.v2u64 & m) | (s.v2u64 & ~m);
#else
    for (int i = 0; i < 2; ++i) r.f64[i] = sse_maxd(d.f64[i], s.f64[i]);
#endif
    return r;
}

#if defined(DW8_HAVE_SIMD_VEC) && defined(DW8_HAS_BUILTIN_SHUFFLE)
#define DW8_SHUFFLE_PS(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, (i0), (i1), 4 + (i2), 4 + (i3)); \
    } while (0)
#define DW8_PSHUFD(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        dw8_v4u32 _sh_s = (s_xmm).v4u32; \
        (d_xmm).v4u32 = __builtin_shufflevector(_sh_s, _sh_s, (i0), (i1), (i2), (i3)); \
    } while (0)
#define DW8_SHUFFLE_PD(d_xmm, s_xmm, i0, i1) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, (i0), 2 + (i1)); \
    } while (0)
#define DW8_UNPCKLPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, 0, 4, 1, 5); \
    } while (0)
#define DW8_UNPCKHPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, 2, 6, 3, 7); \
    } while (0)
#define DW8_UNPCKLPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, 0, 2); \
    } while (0)
#define DW8_UNPCKHPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, 1, 3); \
    } while (0)
#else
#define DW8_SHUFFLE_PS(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[i0]; (d_xmm).u32[1] = _sh_d.u32[i1]; \
        (d_xmm).u32[2] = _sh_s.u32[i2]; (d_xmm).u32[3] = _sh_s.u32[i3]; \
    } while (0)
#define DW8_PSHUFD(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_s.u32[i0]; (d_xmm).u32[1] = _sh_s.u32[i1]; \
        (d_xmm).u32[2] = _sh_s.u32[i2]; (d_xmm).u32[3] = _sh_s.u32[i3]; \
    } while (0)
#define DW8_SHUFFLE_PD(d_xmm, s_xmm, i0, i1) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[i0]; (d_xmm).u64[1] = _sh_s.u64[i1]; \
    } while (0)
#define DW8_UNPCKLPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[0]; (d_xmm).u32[1] = _sh_s.u32[0]; \
        (d_xmm).u32[2] = _sh_d.u32[1]; (d_xmm).u32[3] = _sh_s.u32[1]; \
    } while (0)
#define DW8_UNPCKHPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[2]; (d_xmm).u32[1] = _sh_s.u32[2]; \
        (d_xmm).u32[2] = _sh_d.u32[3]; (d_xmm).u32[3] = _sh_s.u32[3]; \
    } while (0)
#define DW8_UNPCKLPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[0]; (d_xmm).u64[1] = _sh_s.u64[0]; \
    } while (0)
#define DW8_UNPCKHPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[1]; (d_xmm).u64[1] = _sh_s.u64[1]; \
    } while (0)
#endif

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
static inline uint32_t bit_string_op(dw8_flags_t * __restrict fl, uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = rd32(a);
    uint32_t bit = (w >> b) & 1u;
    fl->cf = (bit != 0u);
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) wr32(a, w);
    return bit;
}
static inline uint32_t bit_reg_op(dw8_flags_t * __restrict fl, uint32_t *r, uint32_t idx, int op) {
    unsigned b = idx & 31u;
    uint32_t bit = (*r >> b) & 1u;
    fl->cf = (bit != 0u);
    if      (op == 1) *r |=  (1u << b);
    else if (op == 2) *r &= ~(1u << b);
    else if (op == 3) *r ^=  (1u << b);
    return bit;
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
static inline void   _dw8_wri16_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int16_t i = fpu_to_i16(c, v); memcpy(DW8_PTR_M(m, a), &i, 2); }
static inline void   _dw8_wri32_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int32_t i = fpu_to_i32(c, v); memcpy(DW8_PTR_M(m, a), &i, 4); }
static inline void   _dw8_wri64_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int64_t i = fpu_to_i64(c, v); memcpy(DW8_PTR_M(m, a), &i, 8); }
static inline void   _dw8_wri16_trunc(uint8_t * __restrict m, uint32_t a, double v) { int16_t i = fpu_clamp_i16(trunc(v)); memcpy(DW8_PTR_M(m, a), &i, 2); }
static inline void   _dw8_wri32_trunc(uint8_t * __restrict m, uint32_t a, double v) { int32_t i = fpu_clamp_i32(trunc(v)); memcpy(DW8_PTR_M(m, a), &i, 4); }
static inline void   _dw8_wri64_trunc(uint8_t * __restrict m, uint32_t a, double v) { int64_t i = fpu_clamp_i64(trunc(v)); memcpy(DW8_PTR_M(m, a), &i, 8); }

static inline float  _dw8_rdss(uint8_t * __restrict m, uint32_t a) { float  f; memcpy(&f, DW8_PTR_M(m, a), 4); return f; }
static inline double _dw8_rdsd(uint8_t * __restrict m, uint32_t a) { double d; memcpy(&d, DW8_PTR_M(m, a), 8); return d; }
static inline XMM    _dw8_rdxm(uint8_t * __restrict m, uint32_t a) { XMM x;    memcpy(&x, DW8_PTR_M(m, a), 16); return x; }
static inline void   _dw8_wrss(uint8_t * __restrict m, uint32_t a, float  v) { memcpy(DW8_PTR_M(m, a), &v, 4); }
static inline void   _dw8_wrsd(uint8_t * __restrict m, uint32_t a, double v) { memcpy(DW8_PTR_M(m, a), &v, 8); }
static inline void   _dw8_wrxm(uint8_t * __restrict m, uint32_t a, XMM    v) { memcpy(DW8_PTR_M(m, a), &v, 16); }

static inline void _dw8_op_xlatb(uint8_t * __restrict m, CPU * __restrict c) {
    SET8L(c->eax, _dw8_rd8(m, c->ebx + (uint32_t)R8L(c->eax)));
}
static inline uint32_t _dw8_bit_string_op(uint8_t * __restrict m, dw8_flags_t * __restrict fl,
                                          uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = _dw8_rd32(m, a);
    uint32_t bit = (w >> b) & 1u;
    fl->cf = (bit != 0u);
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) _dw8_wr32(m, a, w);
    return bit;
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

/* ---- Native block fast-paths for REP MOVSB/W/D and REP STOSB/W/D ---- */
static inline void _dw8_rep_movs(uint8_t * __restrict m, CPU * __restrict c, uint32_t esz) {
    uint32_t cnt = c->ecx;
    if (!cnt) return;
    if (DW8_LIKELY(!c->df)) {
        uint64_t total = (uint64_t)cnt * (uint64_t)esz;
        uint32_t si = c->esi;
        uint32_t di = c->edi;
        if (DW8_LIKELY((uint64_t)si + total <= 0x100000000ULL &&
                       (uint64_t)di + total <= 0x100000000ULL)) {
            if (di == si) {
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
            /* Non-overlapping -> memcpy; di < si -> memmove; si < di < si + total MUST replicate forward (LZ77/RLE) */
            if ((uint64_t)di + total <= (uint64_t)si || (uint64_t)si + total <= (uint64_t)di) {
                memcpy(DW8_PTR_M(m, di), DW8_PTR_M(m, si), (size_t)total);
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
            if (di < si) {
                memmove(DW8_PTR_M(m, di), DW8_PTR_M(m, si), (size_t)total);
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
        }
    }
    uint32_t st = c->df ? (uint32_t)(0u - esz) : esz;
    if (esz == 1u) {
        while (cnt--) { _dw8_wr8(m, c->edi, _dw8_rd8(m, c->esi)); c->esi += st; c->edi += st; }
    } else if (esz == 2u) {
        while (cnt--) { _dw8_wr16(m, c->edi, _dw8_rd16(m, c->esi)); c->esi += st; c->edi += st; }
    } else {
        while (cnt--) { _dw8_wr32(m, c->edi, _dw8_rd32(m, c->esi)); c->esi += st; c->edi += st; }
    }
    c->ecx = 0u;
}

static inline void _dw8_rep_stos(uint8_t * __restrict m, CPU * __restrict c, uint32_t esz) {
    uint32_t cnt = c->ecx;
    if (!cnt) return;
    if (DW8_LIKELY(!c->df)) {
        uint64_t total = (uint64_t)cnt * (uint64_t)esz;
        uint32_t di = c->edi;
        if (DW8_LIKELY((uint64_t)di + total <= 0x100000000ULL)) {
            uint8_t *dst = (uint8_t *)DW8_PTR_M(m, di);
            if (esz == 1u) {
                memset(dst, (int)(uint8_t)c->eax, (size_t)total);
            } else if (esz == 2u) {
                uint16_t v = (uint16_t)c->eax;
                if ((uint8_t)v == (uint8_t)(v >> 8)) {
                    memset(dst, (int)(uint8_t)v, (size_t)total);
                } else {
                    for (uint32_t i = 0; i < cnt; ++i) memcpy(dst + (size_t)i * 2u, &v, 2u);
                }
            } else {
                uint32_t v = c->eax;
                uint32_t b0 = v & 0xFFu;
                if (v == (b0 * 0x01010101u)) {
                    memset(dst, (int)b0, (size_t)total);
                } else {
                    for (uint32_t i = 0; i < cnt; ++i) memcpy(dst + (size_t)i * 4u, &v, 4u);
                }
            }
            c->edi = (uint32_t)(di + total);
            c->ecx = 0u;
            return;
        }
    }
    uint32_t st = c->df ? (uint32_t)(0u - esz) : esz;
    if (esz == 1u) {
        uint8_t v = (uint8_t)c->eax;
        while (cnt--) { _dw8_wr8(m, c->edi, v); c->edi += st; }
    } else if (esz == 2u) {
        uint16_t v = (uint16_t)c->eax;
        while (cnt--) { _dw8_wr16(m, c->edi, v); c->edi += st; }
    } else {
        uint32_t v = c->eax;
        while (cnt--) { _dw8_wr32(m, c->edi, v); c->edi += st; }
    }
    c->ecx = 0u;
}

static inline void rep_movs(CPU * __restrict c, uint32_t esz) { _dw8_rep_movs(g_dw8_mem_base, c, esz); }
static inline void rep_stos(CPU * __restrict c, uint32_t esz) { _dw8_rep_stos(g_dw8_mem_base, c, esz); }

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
#define wri16_c(c, a, v)             _dw8_wri16_c(_dw8_m, (c), (a), (v))
#define wri32_c(c, a, v)             _dw8_wri32_c(_dw8_m, (c), (a), (v))
#define wri64_c(c, a, v)             _dw8_wri64_c(_dw8_m, (c), (a), (v))
#define wri16_trunc(a, v)            _dw8_wri16_trunc(_dw8_m, (a), (v))
#define wri32_trunc(a, v)            _dw8_wri32_trunc(_dw8_m, (a), (v))
#define wri64_trunc(a, v)            _dw8_wri64_trunc(_dw8_m, (a), (v))
#define rdf80(a)                     _dw8_rdf80(_dw8_m, (a))
#define wrf80(a, v)                  _dw8_wrf80(_dw8_m, (a), (v))
#define rdss(a)                      _dw8_rdss(_dw8_m, (a))
#define rdsd(a)                      _dw8_rdsd(_dw8_m, (a))
#define rdxm(a)                      _dw8_rdxm(_dw8_m, (a))
#define wrss(a, v)                   _dw8_wrss(_dw8_m, (a), (v))
#define wrsd(a, v)                   _dw8_wrsd(_dw8_m, (a), (v))
#define wrxm(a, v)                   _dw8_wrxm(_dw8_m, (a), (v))
#define atomic_xadd8(a, v)           _dw8_atomic_xadd8(_dw8_m, (a), (v))
#define atomic_cmpxchg8(a, cmp, nv)  _dw8_atomic_cmpxchg8(_dw8_m, (a), (cmp), (nv))
#define atomic_xchg8(a, v)           _dw8_atomic_xchg8(_dw8_m, (a), (v))
#define atomic_and8(a, v)            _dw8_atomic_and8(_dw8_m, (a), (v))
#define atomic_or8(a, v)             _dw8_atomic_or8(_dw8_m, (a), (v))
#define atomic_xor8(a, v)            _dw8_atomic_xor8(_dw8_m, (a), (v))
#define atomic_xadd16(a, v)          _dw8_atomic_xadd16(_dw8_m, (a), (v))
#define atomic_cmpxchg16(a, cmp, nv) _dw8_atomic_cmpxchg16(_dw8_m, (a), (cmp), (nv))
#define atomic_xchg16(a, v)          _dw8_atomic_xchg16(_dw8_m, (a), (v))
#define atomic_and16(a, v)           _dw8_atomic_and16(_dw8_m, (a), (v))
#define atomic_or16(a, v)            _dw8_atomic_or16(_dw8_m, (a), (v))
#define atomic_xor16(a, v)           _dw8_atomic_xor16(_dw8_m, (a), (v))
#define atomic_xadd32(a, v)          _dw8_atomic_xadd32(_dw8_m, (a), (v))
#define atomic_cmpxchg32(a, cmp, nv) _dw8_atomic_cmpxchg32(_dw8_m, (a), (cmp), (nv))
#define atomic_xchg32(a, v)          _dw8_atomic_xchg32(_dw8_m, (a), (v))
#define atomic_and32(a, v)           _dw8_atomic_and32(_dw8_m, (a), (v))
#define atomic_or32(a, v)            _dw8_atomic_or32(_dw8_m, (a), (v))
#define atomic_xor32(a, v)           _dw8_atomic_xor32(_dw8_m, (a), (v))
#define atomic_xadd64(a, v)          _dw8_atomic_xadd64(_dw8_m, (a), (v))
#define atomic_cmpxchg64(a, cmp, nv) _dw8_atomic_cmpxchg64(_dw8_m, (a), (cmp), (nv))
#define atomic_xchg64(a, v)          _dw8_atomic_xchg64(_dw8_m, (a), (v))
#define op_xlatb(c)                  _dw8_op_xlatb(_dw8_m, (c))
#define bit_string_op(fl, a, i, op)  _dw8_bit_string_op(_dw8_m, (fl), (a), (i), (op))
#define rep_movs(c, esz)             _dw8_rep_movs(_dw8_m, (c), (esz))
#define rep_stos(c, esz)             _dw8_rep_stos(_dw8_m, (c), (esz))
#endif /* DW8_USE_LOCAL_MEM */

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_CPU_H */
