/*
 * runtime/core/dw8_abi.h
 *
 * Single source of truth for the IR/ABI contract between the x86-32 -> C
 * lifter (tools/lift/dw8_lift.py + third_party/pcrecomp/tools/lift/
 * lift32_cpu.py), the generated C chunks (generated/chunks/dw8_chunk_*.c)
 * and the runtime (runtime/core/). Everything an IR middle layer, a difftest
 * harness or an ABI-recovery pass needs to know about the guest/host boundary
 * is consolidated here:
 *
 *   1. CPU state layout (stable offsets, published as DW8_OFF_* constants)
 *   2. Lifted-function signature and registration contract
 *   3. EFLAGS bitmask constants and the flag-liveness contract
 *   4. x87 (FPU) state contract
 *   5. Dispatch entry points
 *   6. Import / COM thunk signatures and the synthetic VA ranges
 *
 * This header adds nothing at runtime: it only re-exports and documents.
 * cpu.h stays the primitive header (memory access, atomics, flag helpers);
 * dispatch.h stays the dispatcher interface; mem.h owns the guest VA-space
 * layout. Include this instead of guessing any of the above.
 */
#ifndef DW8_RECOMP_ABI_H
#define DW8_RECOMP_ABI_H

#define DW8_ABI_VERSION 2

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "dispatch.h"
#include "mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =====================================================================
 * 1. CPU state layout
 *
 * The CPU struct in cpu.h is the guest-visible machine state. Generated
 * code and the runtime access it by field name, but the IR middle layer
 * and any future binary-level tooling need stable byte offsets. The
 * DW8_OFF_* constants below are compile-time offsetof() results, so they
 * cannot drift from the struct; the static asserts pin the invariants the
 * lifter relies on (16-byte-aligned XMM array, GPR block first).
 * ===================================================================== */
#define DW8_OFF_EAX          offsetof(CPU, eax)
#define DW8_OFF_ECX          offsetof(CPU, ecx)
#define DW8_OFF_EDX          offsetof(CPU, edx)
#define DW8_OFF_EBX          offsetof(CPU, ebx)
#define DW8_OFF_ESP          offsetof(CPU, esp)
#define DW8_OFF_EBP          offsetof(CPU, ebp)
#define DW8_OFF_ESI          offsetof(CPU, esi)
#define DW8_OFF_EDI          offsetof(CPU, edi)
#define DW8_OFF_EIP          offsetof(CPU, eip)
#define DW8_OFF_DF           offsetof(CPU, df)
#define DW8_OFF_EFLAGS_CACHE offsetof(CPU, eflags_cache)
#define DW8_OFF_FPU_TOP      offsetof(CPU, fpu_top)
#define DW8_OFF_FPU_SW       offsetof(CPU, fpu_sw)
#define DW8_OFF_FS_BASE      offsetof(CPU, fs_base)
#define DW8_OFF_FPU_CW_XOR   offsetof(CPU, fpu_cw_xor)
#define DW8_OFF_FPU_TW       offsetof(CPU, fpu_tw)
#define DW8_OFF_MXCSR_XOR    offsetof(CPU, mxcsr_xor)
#define DW8_OFF_ST           offsetof(CPU, st)
#define DW8_OFF_FPU_ST       offsetof(CPU, fpu_st)
#define DW8_OFF_XMM          offsetof(CPU, xmm)
#define DW8_OFF_FPU_EXT      offsetof(CPU, fpu_ext)
#define DW8_OFF_FPU_SHADOW   offsetof(CPU, fpu_shadow_bits)

/* GPR block layout: eax..edi are 8-byte union-isolated slots (+0x00..+0x3F),
 * followed by control/FPU/MXCSR words (+0x40..+0x5F) and double st[8] (+0x60..+0x9F).
 * Arithmetic flags live as C local bools (dw8_flags_t) inside lifted functions.
 *
 * Crash-handler 160-byte prefix lock: `dw8_cpu_view_t` in runtime/debug/dw8_crash_handler.c
 * inspects `eax..st[7]` without including `cpu.h` (to enforce zero `-ffixed-x28`
 * leakage). Every field in the 160-byte prefix is locked here at compile time. */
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
} dw8_abi_cpu_crash_view_t;

#ifdef __cplusplus
#define DW8_ABI_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define DW8_ABI_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
DW8_ABI_ASSERT(offsetof(CPU, ecx) - offsetof(CPU, eax) == 8, "GPRs must be 8-byte isolated");
DW8_ABI_ASSERT(offsetof(CPU, edi) - offsetof(CPU, eax) == 56, "8 GPRs must span 64 bytes");
DW8_ABI_ASSERT(offsetof(CPU, eip) == 64, "eip must start at +0x40 after 8x8B GPR block");
DW8_ABI_ASSERT(offsetof(CPU, eax)          == offsetof(dw8_abi_cpu_crash_view_t, eax),          "dw8_cpu_view_t.eax drift");
DW8_ABI_ASSERT(offsetof(CPU, ecx)          == offsetof(dw8_abi_cpu_crash_view_t, ecx),          "dw8_cpu_view_t.ecx drift");
DW8_ABI_ASSERT(offsetof(CPU, edx)          == offsetof(dw8_abi_cpu_crash_view_t, edx),          "dw8_cpu_view_t.edx drift");
DW8_ABI_ASSERT(offsetof(CPU, ebx)          == offsetof(dw8_abi_cpu_crash_view_t, ebx),          "dw8_cpu_view_t.ebx drift");
DW8_ABI_ASSERT(offsetof(CPU, esp)          == offsetof(dw8_abi_cpu_crash_view_t, esp),          "dw8_cpu_view_t.esp drift");
DW8_ABI_ASSERT(offsetof(CPU, ebp)          == offsetof(dw8_abi_cpu_crash_view_t, ebp),          "dw8_cpu_view_t.ebp drift");
DW8_ABI_ASSERT(offsetof(CPU, esi)          == offsetof(dw8_abi_cpu_crash_view_t, esi),          "dw8_cpu_view_t.esi drift");
DW8_ABI_ASSERT(offsetof(CPU, edi)          == offsetof(dw8_abi_cpu_crash_view_t, edi),          "dw8_cpu_view_t.edi drift");
DW8_ABI_ASSERT(offsetof(CPU, eip)          == offsetof(dw8_abi_cpu_crash_view_t, eip),          "dw8_cpu_view_t.eip drift");
DW8_ABI_ASSERT(offsetof(CPU, df)           == offsetof(dw8_abi_cpu_crash_view_t, df),           "dw8_cpu_view_t.df drift");
DW8_ABI_ASSERT(offsetof(CPU, eflags_cache) == offsetof(dw8_abi_cpu_crash_view_t, eflags_cache), "dw8_cpu_view_t.eflags_cache drift");
DW8_ABI_ASSERT(offsetof(CPU, fpu_top)      == offsetof(dw8_abi_cpu_crash_view_t, fpu_top),      "dw8_cpu_view_t.fpu_top drift");
DW8_ABI_ASSERT(offsetof(CPU, fpu_sw)       == offsetof(dw8_abi_cpu_crash_view_t, fpu_sw),       "dw8_cpu_view_t.fpu_sw drift");
DW8_ABI_ASSERT(offsetof(CPU, fs_base)      == offsetof(dw8_abi_cpu_crash_view_t, fs_base),      "dw8_cpu_view_t.fs_base drift");
DW8_ABI_ASSERT(offsetof(CPU, fpu_cw_xor)   == offsetof(dw8_abi_cpu_crash_view_t, fpu_cw_xor),   "dw8_cpu_view_t.fpu_cw_xor drift");
DW8_ABI_ASSERT(offsetof(CPU, fpu_tw)       == offsetof(dw8_abi_cpu_crash_view_t, fpu_tw),       "dw8_cpu_view_t.fpu_tw drift");
DW8_ABI_ASSERT(offsetof(CPU, mxcsr_xor)    == offsetof(dw8_abi_cpu_crash_view_t, mxcsr_xor),    "dw8_cpu_view_t.mxcsr_xor drift");
DW8_ABI_ASSERT(offsetof(CPU, st)           == offsetof(dw8_abi_cpu_crash_view_t, st),           "dw8_cpu_view_t.st drift");
DW8_ABI_ASSERT(sizeof(dw8_abi_cpu_crash_view_t) == 160u, "dw8_abi_cpu_crash_view_t must be 160 bytes");
DW8_ABI_ASSERT(offsetof(CPU, xmm) == sizeof(dw8_abi_cpu_crash_view_t), "CPU::xmm must follow 160B crash view prefix");
DW8_ABI_ASSERT(sizeof(XMM) == 16, "XMM must be 16 bytes");
DW8_ABI_ASSERT((offsetof(CPU, xmm) & 15u) == 0u, "CPU::xmm must be 16-byte aligned");
DW8_ABI_ASSERT((offsetof(CPU, fpu_ext) & 15u) == 0u, "CPU::fpu_ext must be 16-byte aligned");
DW8_ABI_ASSERT(sizeof(((CPU *)0)->st) == 8 * sizeof(double), "x87 stack must be double st[8]");
DW8_ABI_ASSERT(offsetof(CPU, mxcsr_xor) > offsetof(CPU, fpu_cw_xor), "mxcsr_xor must trail fpu_cw_xor");
DW8_ABI_ASSERT(sizeof(((CPU *)0)->mxcsr_xor) == sizeof(uint32_t), "mxcsr_xor must be uint32_t");
DW8_ABI_ASSERT(sizeof(CPU) <= 512u, "CPU struct bloated; keep <= 512 bytes");

/* Guest address translation: every guest VA is an offset into the 4 GiB
 * flat window at g_dw8_mem_base (DW8_PTR). Launch.exe is strictly
 * non-ASLR at ImageBase 0x00400000, so g_image_delta == 0 and GVA(x) == x
 * unless DW8_DYNAMIC_IMAGE_DELTA is defined. */
#define DW8_TEXT_START  0x00401000u   /* .text of Launch.exe */
#define DW8_TEXT_END    0x009D3000u   /* end of .text (exclusive) */
#define DW8_BIND_VA     0x00D88000u   /* .bind: pure data (Koei bind table) */
#define DW8_BIND_SIZE   0x00024000u   /* verified against Launch.exe PE header */

/* =====================================================================
 * 1b. 5-Domain TBAA / noalias Pointer Disambiguation
 *
 * Guest memory accesses are partitioned into 5 mutually disjoint domains:
 *   1. cpu_state        : CPU * __restrict c
 *   2. guest_stack      : [0x0E800000, 0x10000000) + worker stacks
 *   3. guest_rdata_bind : .rdata [0x009D3000, 0x00A4A000) + .bind [0x00D88000, 0x00DAC000)
 *   4. guest_tls        : FS:[...] per-thread TIB [0x00010000, 0x00100000)
 *   5. guest_heap_data  : .data [0x00A4A000, 0x00D2D000) + heap [0x10000000, 0x80000000)
 * ===================================================================== */
#if defined(__GNUC__) || defined(__clang__)
#define DW8_NOALIAS    __restrict
#define DW8_NOINLINE   __attribute__((noinline))
#define DW8_WEAK_SYM   __attribute__((weak))
#define DW8_ALIGNED(n) __attribute__((aligned(n)))
#define DW8_MAY_ALIAS  __attribute__((__may_alias__))
#else
#define DW8_NOALIAS
#define DW8_NOINLINE
#define DW8_WEAK_SYM
#define DW8_ALIGNED(n)
#define DW8_MAY_ALIAS
#endif

#define DW8_DOMAIN_CPU_STATE   0u
#define DW8_DOMAIN_STACK       1u
#define DW8_DOMAIN_RDATA_BIND  2u
#define DW8_DOMAIN_TLS         3u
#define DW8_DOMAIN_HEAP_DATA   4u

#define DW8_STACK_DOMAIN_LO    0x0E800000u
#define DW8_STACK_DOMAIN_HI    0x10000000u
#define DW8_RDATA_DOMAIN_LO    0x009D3000u
#define DW8_RDATA_DOMAIN_HI    0x00A4A000u
#define DW8_DATA_DOMAIN_LO     0x00A4A000u
#define DW8_DATA_DOMAIN_HI     0x00D2D000u
#define DW8_TLS_DOMAIN_LO      0x00010000u
#define DW8_TLS_DOMAIN_HI      0x00100000u
#define DW8_HEAP_DOMAIN_LO     0x10000000u
#define DW8_HEAP_DOMAIN_HI     0x80000000u

#define DW8_DEF_TBAA_DOMAIN(dom) \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { uint8_t  v; } dw8_tbaa_##dom##_u8_t;  \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { uint16_t v; } dw8_tbaa_##dom##_u16_t; \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { uint32_t v; } dw8_tbaa_##dom##_u32_t; \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { uint64_t v; } dw8_tbaa_##dom##_u64_t; \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { float    v; } dw8_tbaa_##dom##_f32_t; \
    typedef struct DW8_ALIGNED(1) DW8_MAY_ALIAS { double   v; } dw8_tbaa_##dom##_f64_t;

DW8_DEF_TBAA_DOMAIN(stk)
DW8_DEF_TBAA_DOMAIN(ro)
DW8_DEF_TBAA_DOMAIN(tls)
DW8_DEF_TBAA_DOMAIN(heap)

typedef CPU * DW8_NOALIAS dw8_cpu_state_ptr_t;
typedef uint8_t * DW8_NOALIAS dw8_guest_stack_ptr_t;
typedef const uint8_t * DW8_NOALIAS dw8_guest_rdata_ptr_t;
typedef uint8_t * DW8_NOALIAS dw8_guest_tls_ptr_t;
typedef uint8_t * DW8_NOALIAS dw8_guest_heap_ptr_t;

#define DW8_DEF_TBAA_ACCESSORS(dom) \
    static inline uint8_t _dw8_rd8_##dom(uint8_t * DW8_NOALIAS m, uint32_t a) { \
        return ((const dw8_tbaa_##dom##_u8_t *)DW8_PTR_M(m, a))->v; \
    } \
    static inline uint16_t _dw8_rd16_##dom(uint8_t * DW8_NOALIAS m, uint32_t a) { \
        return ((const dw8_tbaa_##dom##_u16_t *)DW8_PTR_M(m, a))->v; \
    } \
    static inline uint32_t _dw8_rd32_##dom(uint8_t * DW8_NOALIAS m, uint32_t a) { \
        return ((const dw8_tbaa_##dom##_u32_t *)DW8_PTR_M(m, a))->v; \
    } \
    static inline uint64_t _dw8_rd64_##dom(uint8_t * DW8_NOALIAS m, uint32_t a) { \
        return ((const dw8_tbaa_##dom##_u64_t *)DW8_PTR_M(m, a))->v; \
    } \
    static inline void _dw8_wr8_##dom(uint8_t * DW8_NOALIAS m, uint32_t a, uint8_t v) { \
        ((dw8_tbaa_##dom##_u8_t *)DW8_PTR_M(m, a))->v = v; \
    } \
    static inline void _dw8_wr16_##dom(uint8_t * DW8_NOALIAS m, uint32_t a, uint16_t v) { \
        ((dw8_tbaa_##dom##_u16_t *)DW8_PTR_M(m, a))->v = v; \
    } \
    static inline void _dw8_wr32_##dom(uint8_t * DW8_NOALIAS m, uint32_t a, uint32_t v) { \
        ((dw8_tbaa_##dom##_u32_t *)DW8_PTR_M(m, a))->v = v; \
    } \
    static inline void _dw8_wr64_##dom(uint8_t * DW8_NOALIAS m, uint32_t a, uint64_t v) { \
        ((dw8_tbaa_##dom##_u64_t *)DW8_PTR_M(m, a))->v = v; \
    }

DW8_DEF_TBAA_ACCESSORS(stk)
DW8_DEF_TBAA_ACCESSORS(ro)
DW8_DEF_TBAA_ACCESSORS(tls)
DW8_DEF_TBAA_ACCESSORS(heap)

/* ARMv9.2 (+rcpc3) TSO acquire/release accessors for PE .data/.bss shared globals.
 * Aligned loads/stores emit single-instruction ldapr/stlr; unaligned fall back to fence + memcpy. */
static inline uint8_t _dw8_rd8_tso(uint8_t * DW8_NOALIAS m, uint32_t a) {
    return __atomic_load_n((const uint8_t *)DW8_PTR_M(m, a), __ATOMIC_ACQUIRE);
}
static inline uint16_t _dw8_rd16_tso(uint8_t * DW8_NOALIAS m, uint32_t a) {
    if (DW8_LIKELY((a & 1u) == 0u)) {
        return __atomic_load_n((const uint16_t *)DW8_PTR_M(m, a), __ATOMIC_ACQUIRE);
    }
    uint16_t v; memcpy(&v, DW8_PTR_M(m, a), 2);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}
static inline uint32_t _dw8_rd32_tso(uint8_t * DW8_NOALIAS m, uint32_t a) {
    if (DW8_LIKELY((a & 3u) == 0u)) {
        return __atomic_load_n((const uint32_t *)DW8_PTR_M(m, a), __ATOMIC_ACQUIRE);
    }
    uint32_t v; memcpy(&v, DW8_PTR_M(m, a), 4);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}
static inline uint64_t _dw8_rd64_tso(uint8_t * DW8_NOALIAS m, uint32_t a) {
    if (DW8_LIKELY((a & 7u) == 0u)) {
        return __atomic_load_n((const uint64_t *)DW8_PTR_M(m, a), __ATOMIC_ACQUIRE);
    }
    uint64_t v; memcpy(&v, DW8_PTR_M(m, a), 8);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}
static inline void _dw8_wr8_tso(uint8_t * DW8_NOALIAS m, uint32_t a, uint8_t v) {
    __atomic_store_n((uint8_t *)DW8_PTR_M(m, a), v, __ATOMIC_RELEASE);
}
static inline void _dw8_wr16_tso(uint8_t * DW8_NOALIAS m, uint32_t a, uint16_t v) {
    if (DW8_LIKELY((a & 1u) == 0u)) {
        __atomic_store_n((uint16_t *)DW8_PTR_M(m, a), v, __ATOMIC_RELEASE);
        return;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(DW8_PTR_M(m, a), &v, 2);
}
static inline void _dw8_wr32_tso(uint8_t * DW8_NOALIAS m, uint32_t a, uint32_t v) {
    if (DW8_LIKELY((a & 3u) == 0u)) {
        __atomic_store_n((uint32_t *)DW8_PTR_M(m, a), v, __ATOMIC_RELEASE);
        return;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(DW8_PTR_M(m, a), &v, 4);
}
static inline void _dw8_wr64_tso(uint8_t * DW8_NOALIAS m, uint32_t a, uint64_t v) {
    if (DW8_LIKELY((a & 7u) == 0u)) {
        __atomic_store_n((uint64_t *)DW8_PTR_M(m, a), v, __ATOMIC_RELEASE);
        return;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(DW8_PTR_M(m, a), &v, 8);
}

#ifdef DW8_USE_LOCAL_MEM
#define rd8_stk(a)      _dw8_rd8_stk(_dw8_m, (a))
#define rd16_stk(a)     _dw8_rd16_stk(_dw8_m, (a))
#define rd32_stk(a)     _dw8_rd32_stk(_dw8_m, (a))
#define rd64_stk(a)     _dw8_rd64_stk(_dw8_m, (a))
#define wr8_stk(a, v)   _dw8_wr8_stk(_dw8_m, (a), (v))
#define wr16_stk(a, v)  _dw8_wr16_stk(_dw8_m, (a), (v))
#define wr32_stk(a, v)  _dw8_wr32_stk(_dw8_m, (a), (v))
#define wr64_stk(a, v)  _dw8_wr64_stk(_dw8_m, (a), (v))
#define rd8_ro(a)       _dw8_rd8_ro(_dw8_m, (a))
#define rd16_ro(a)      _dw8_rd16_ro(_dw8_m, (a))
#define rd32_ro(a)      _dw8_rd32_ro(_dw8_m, (a))
#define rd64_ro(a)      _dw8_rd64_ro(_dw8_m, (a))
#define rd8_tls(a)      _dw8_rd8_tls(_dw8_m, (a))
#define rd16_tls(a)     _dw8_rd16_tls(_dw8_m, (a))
#define rd32_tls(a)     _dw8_rd32_tls(_dw8_m, (a))
#define rd64_tls(a)     _dw8_rd64_tls(_dw8_m, (a))
#define wr8_tls(a, v)   _dw8_wr8_tls(_dw8_m, (a), (v))
#define wr16_tls(a, v)  _dw8_wr16_tls(_dw8_m, (a), (v))
#define wr32_tls(a, v)  _dw8_wr32_tls(_dw8_m, (a), (v))
#define wr64_tls(a, v)  _dw8_wr64_tls(_dw8_m, (a), (v))
#define rd8_tso(a)      _dw8_rd8_tso(_dw8_m, (a))
#define rd16_tso(a)     _dw8_rd16_tso(_dw8_m, (a))
#define rd32_tso(a)     _dw8_rd32_tso(_dw8_m, (a))
#define rd64_tso(a)     _dw8_rd64_tso(_dw8_m, (a))
#define wr8_tso(a, v)   _dw8_wr8_tso(_dw8_m, (a), (v))
#define wr16_tso(a, v)  _dw8_wr16_tso(_dw8_m, (a), (v))
#define wr32_tso(a, v)  _dw8_wr32_tso(_dw8_m, (a), (v))
#define wr64_tso(a, v)  _dw8_wr64_tso(_dw8_m, (a), (v))
#define rd8_heap(a)     _dw8_rd8_heap(_dw8_m, (a))
#define rd16_heap(a)    _dw8_rd16_heap(_dw8_m, (a))
#define rd32_heap(a)    _dw8_rd32_heap(_dw8_m, (a))
#define rd64_heap(a)    _dw8_rd64_heap(_dw8_m, (a))
#define wr8_heap(a, v)  _dw8_wr8_heap(_dw8_m, (a), (v))
#define wr16_heap(a, v) _dw8_wr16_heap(_dw8_m, (a), (v))
#define wr32_heap(a, v) _dw8_wr32_heap(_dw8_m, (a), (v))
#define wr64_heap(a, v) _dw8_wr64_heap(_dw8_m, (a), (v))
#else
#define rd8_stk(a)      _dw8_rd8_stk(DW8_MEM_BASE_PTR, (a))
#define rd16_stk(a)     _dw8_rd16_stk(DW8_MEM_BASE_PTR, (a))
#define rd32_stk(a)     _dw8_rd32_stk(DW8_MEM_BASE_PTR, (a))
#define rd64_stk(a)     _dw8_rd64_stk(DW8_MEM_BASE_PTR, (a))
#define wr8_stk(a, v)   _dw8_wr8_stk(DW8_MEM_BASE_PTR, (a), (v))
#define wr16_stk(a, v)  _dw8_wr16_stk(DW8_MEM_BASE_PTR, (a), (v))
#define wr32_stk(a, v)  _dw8_wr32_stk(DW8_MEM_BASE_PTR, (a), (v))
#define wr64_stk(a, v)  _dw8_wr64_stk(DW8_MEM_BASE_PTR, (a), (v))
#define rd8_ro(a)       _dw8_rd8_ro(DW8_MEM_BASE_PTR, (a))
#define rd16_ro(a)      _dw8_rd16_ro(DW8_MEM_BASE_PTR, (a))
#define rd32_ro(a)      _dw8_rd32_ro(DW8_MEM_BASE_PTR, (a))
#define rd64_ro(a)      _dw8_rd64_ro(DW8_MEM_BASE_PTR, (a))
#define rd8_tls(a)      _dw8_rd8_tls(DW8_MEM_BASE_PTR, (a))
#define rd16_tls(a)     _dw8_rd16_tls(DW8_MEM_BASE_PTR, (a))
#define rd32_tls(a)     _dw8_rd32_tls(DW8_MEM_BASE_PTR, (a))
#define rd64_tls(a)     _dw8_rd64_tls(DW8_MEM_BASE_PTR, (a))
#define wr8_tls(a, v)   _dw8_wr8_tls(DW8_MEM_BASE_PTR, (a), (v))
#define wr16_tls(a, v)  _dw8_wr16_tls(DW8_MEM_BASE_PTR, (a), (v))
#define wr32_tls(a, v)  _dw8_wr32_tls(DW8_MEM_BASE_PTR, (a), (v))
#define wr64_tls(a, v)  _dw8_wr64_tls(DW8_MEM_BASE_PTR, (a), (v))
#define rd8_tso(a)      _dw8_rd8_tso(DW8_MEM_BASE_PTR, (a))
#define rd16_tso(a)     _dw8_rd16_tso(DW8_MEM_BASE_PTR, (a))
#define rd32_tso(a)     _dw8_rd32_tso(DW8_MEM_BASE_PTR, (a))
#define rd64_tso(a)     _dw8_rd64_tso(DW8_MEM_BASE_PTR, (a))
#define wr8_tso(a, v)   _dw8_wr8_tso(DW8_MEM_BASE_PTR, (a), (v))
#define wr16_tso(a, v)  _dw8_wr16_tso(DW8_MEM_BASE_PTR, (a), (v))
#define wr32_tso(a, v)  _dw8_wr32_tso(DW8_MEM_BASE_PTR, (a), (v))
#define wr64_tso(a, v)  _dw8_wr64_tso(DW8_MEM_BASE_PTR, (a), (v))
#define rd8_heap(a)     _dw8_rd8_heap(DW8_MEM_BASE_PTR, (a))
#define rd16_heap(a)    _dw8_rd16_heap(DW8_MEM_BASE_PTR, (a))
#define rd32_heap(a)    _dw8_rd32_heap(DW8_MEM_BASE_PTR, (a))
#define rd64_heap(a)    _dw8_rd64_heap(DW8_MEM_BASE_PTR, (a))
#define wr8_heap(a, v)  _dw8_wr8_heap(DW8_MEM_BASE_PTR, (a), (v))
#define wr16_heap(a, v) _dw8_wr16_heap(DW8_MEM_BASE_PTR, (a), (v))
#define wr32_heap(a, v) _dw8_wr32_heap(DW8_MEM_BASE_PTR, (a), (v))
#define wr64_heap(a, v) _dw8_wr64_heap(DW8_MEM_BASE_PTR, (a), (v))
#endif

/* Runtime toggle for _orig weak-symbol fallback (1 = force _orig path) */
extern uint32_t g_dw8_force_orig;

/* =====================================================================
 * 1c. ARM64 -ffixed-x28 Guest Base Register & Save/Restore Trampolines
 *
 * All dw8_runtime and generated/chunks TUs compile with -ffixed-x28 on
 * AArch64 so x28 caches g_dw8_mem_base. External .so / JNI / OS / pthread
 * boundaries cross through __attribute__((noinline)) trampolines below.
 * ===================================================================== */
#ifdef __aarch64__
/* dw8_x28_base is declared in cpu.h when DW8_USE_FIXED_X28 is defined */
DW8_NOINLINE uint64_t dw8_x28_enter_host(void);
DW8_NOINLINE void     dw8_x28_exit_host(uint64_t saved_x28);
DW8_NOINLINE void     dw8_x28_reload_base(void);
DW8_NOINLINE void     dw8_x28_ensure_base(void);
DW8_NOINLINE void     dw8_x28_trampoline(void (*fn)(void *), void *arg);
DW8_NOINLINE void     dw8_x28_call_guest(dw8_lifted_fn fn, CPU *c);
DW8_NOINLINE void     dw8_x28_dispatch(CPU *c, uint32_t target_va);

#define DW8_X28_ENTER_HOST() \
    uint64_t _dw8_x28_saved_ = dw8_x28_enter_host()
#define DW8_X28_EXIT_HOST() \
    dw8_x28_exit_host(_dw8_x28_saved_)
#else
static inline void dw8_x28_reload_base(void) {}
static inline void dw8_x28_ensure_base(void) {}
static inline void dw8_x28_trampoline(void (*fn)(void *), void *arg) { if (fn) fn(arg); }
static inline void dw8_x28_call_guest(dw8_lifted_fn fn, CPU *c) { if (fn) fn(c); }
static inline void dw8_x28_dispatch(CPU *c, uint32_t target_va) { dispatch(c, target_va); }
#define DW8_X28_ENTER_HOST() do {} while (0)
#define DW8_X28_EXIT_HOST()  do {} while (0)
#endif

/* =====================================================================
 * 1d. LRCPC3 Lock-Free Monomorphic / Bimorphic Inline Cache
 * ===================================================================== */
typedef struct DW8_ALIGNED(16) {
    uint32_t      cached_va;
    uint32_t      miss_cnt;
    dw8_lifted_fn fn;
} dw8_ic_slot_t;
DW8_ABI_ASSERT(sizeof(dw8_ic_slot_t) == 16, "dw8_ic_slot_t must be 16 bytes");

typedef struct DW8_ALIGNED(16) {
    dw8_ic_slot_t primary;
    dw8_ic_slot_t secondary;
} dw8_ic_bimorphic_t;
DW8_ABI_ASSERT(sizeof(dw8_ic_bimorphic_t) == 32, "dw8_ic_bimorphic_t must be 32 bytes");

#define DW8_IC_BUSY_VA 0xFFFFFFFFu

static inline uint32_t dw8_ic_load_acq_u32(const uint32_t *p) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_RCPC)
    uint32_t v;
    __asm__ volatile("ldapur %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static inline void dw8_ic_store_rel_u32(uint32_t *p, uint32_t v) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_RCPC)
    __asm__ volatile("stlur %w1, [%0]" :: "r"(p), "r"(v) : "memory");
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

void dw8_ic_miss_resolve(CPU *c, dw8_ic_slot_t *slot, uint32_t target_va);
void dw8_ic2_miss_resolve(CPU *c, dw8_ic_bimorphic_t *bic, uint32_t target_va);

static inline void dw8_ic_call(CPU *c, dw8_ic_slot_t *slot, uint32_t target_va) {
    if (DW8_LIKELY(target_va != 0u && target_va != DW8_IC_BUSY_VA)) {
        uint32_t cva = dw8_ic_load_acq_u32(&slot->cached_va);
        if (DW8_LIKELY(cva == target_va)) {
            dw8_lifted_fn fn = __atomic_load_n(&slot->fn, __ATOMIC_RELAXED);
            if (DW8_LIKELY(fn != NULL)) {
                fn(c);
                return;
            }
        }
    }
    dw8_ic_miss_resolve(c, slot, target_va);
}

static inline void dw8_ic2_call(CPU *c, dw8_ic_bimorphic_t *bic, uint32_t target_va) {
    if (DW8_LIKELY(target_va != 0u && target_va != DW8_IC_BUSY_VA)) {
        uint32_t cva0 = dw8_ic_load_acq_u32(&bic->primary.cached_va);
        if (DW8_LIKELY(cva0 == target_va)) {
            dw8_lifted_fn fn = __atomic_load_n(&bic->primary.fn, __ATOMIC_RELAXED);
            if (DW8_LIKELY(fn != NULL)) {
                fn(c);
                return;
            }
        }
        uint32_t cva1 = dw8_ic_load_acq_u32(&bic->secondary.cached_va);
        if (DW8_LIKELY(cva1 == target_va)) {
            dw8_lifted_fn fn = __atomic_load_n(&bic->secondary.fn, __ATOMIC_RELAXED);
            if (DW8_LIKELY(fn != NULL)) {
                fn(c);
                return;
            }
        }
    }
    dw8_ic2_miss_resolve(c, bic, target_va);
}

/* =====================================================================
 * 2. Lifted-function signature and registration contract
 *
 * Every lifted guest function becomes one host C function:
 *
 *     void L_XXXXXX(CPU *c);
 *
 * - Host calling convention (cdecl on both x86_64 and ARM64), one argument,
 *   no return value. The CPU* carries ALL guest state; a lifted function
 *   never touches guest memory except through the rd8/rd16/rd32/rd64,
 *   wr8/wr16/wr32/wr64 and atomic helpers.
 * - The function starts with guest EIP already set to its own VA and ends
 *   when it falls off the end or executes a ret/jmp that dispatch() handles.
 * - Registration: generated/chunks/dw8_lifted_table.c defines
 *   g_dw8_lifted_funcs[] (dw8_func_entry_t {va, fn}, sorted by va) and
 *   g_dw8_lifted_count. dispatch() binary-searches it.
 * ===================================================================== */
/* dw8_lifted_fn is typedef'd in cpu.h: typedef void (*dw8_lifted_fn)(CPU *c); */
typedef void (*dw8_lifted_fn_t)(CPU *c);   /* explicit alias for the IR layer */
DW8_ABI_ASSERT(sizeof(dw8_lifted_fn_t) == sizeof(dw8_lifted_fn), "lifted-fn alias mismatch");

/* =====================================================================
 * 3. EFLAGS bitmask constants and the flag-liveness contract
 *
 * Mirrors the F_* constants in tools/lift/dw8_lift.py. A lifted function
 * stores flags as individual uint32_t fields (cf, zf, ...), never packed;
 * the masks below are only used by the liveness analysis and difftest.
 *
 * Flag-liveness contract (whole-program inter-procedural, solved in
 * dw8_lift.py before emission):
 *   - entry_live_in[va]:  flags a caller may have set that the function
 *     reads before writing (0 = function ignores incoming flags).
 *   - ret_live_out[va]:   flags the function must leave set on return
 *     (0 = all flags dead at ret; ALL_FLAGS = nothing killed).
 *   - must_kill[va]:      flags the function is guaranteed to overwrite.
 *   - Conservative rule: across a call, ret, external jmp or indirect jmp
 *     ALL_FLAGS is preserved unless the solver proved otherwise; the
 *     emitted code then uses minimal flag helpers (flags_logic32,
 *     flags_inc32, ...) instead of full recomputation.
 *   - A difftest comparing against the original binary must therefore
 *     compare only the flags in ret_live_out at each observed exit.
 * ===================================================================== */
#define DW8_F_CF   (1u << 0)
#define DW8_F_ZF   (1u << 1)
#define DW8_F_SF   (1u << 2)
#define DW8_F_OF   (1u << 3)
#define DW8_F_PF   (1u << 4)
#define DW8_F_AF   (1u << 5)
#define DW8_FLAGS_ALL     (DW8_F_CF | DW8_F_ZF | DW8_F_SF | DW8_F_OF | DW8_F_PF | DW8_F_AF)
#define DW8_FLAGS_LOGIC   (DW8_F_CF | DW8_F_ZF | DW8_F_SF | DW8_F_OF | DW8_F_PF)
#define DW8_FLAGS_INCDEC  (DW8_F_ZF | DW8_F_SF | DW8_F_OF | DW8_F_PF | DW8_F_AF)
#define DW8_FLAGS_SHIFT   (DW8_F_CF | DW8_F_ZF | DW8_F_SF | DW8_F_PF)

/* =====================================================================
 * 4. x87 (FPU) state contract
 *
 * - st[8]: eight double-precision registers. The 80-bit intermediate
 *   precision of real x87 is NOT modelled (see research report gap G2):
 *   results are rounded to double, so PE (precision) is never raised and
 *   UE (underflow) is approximated by a denormal result.
 * - fpu_top: index (0..7) of the register at the top of the stack; push
 *   decrements, pop increments, both modulo 8.
 * - fpu_sw: the 8087 status word. Bits 0-5 are the exception flags
 *   IE/DE/ZE/OE/UE/PE (FPU_EXC_* in cpu.h); bits 8/9/14 are C1/C0/C3
 *   (C0 = bit 8, C3 = bit 14, C2 = bit 2 is unused by this model).
 *   fnstsw reports fpu_sw directly; fnclex/fclex clear bits 0-5 only.
 * - fpu_cw_xor: XOR mask applied to the control word on every FPU op
 *   (lets the runtime flip rounding mode / precision without lifting it).
 * - fldenv/fnstenv move only the control word (env byte 0) and the status
 *   word (env byte 4, masked 0x473F); tag, IP and operand fields are not
 *   modelled. fnsave/frstor round-trip the full status word.
 * - Exception raising goes through fpu_raise/fpu_binop/fpu_sqrt/
 *   fcompare_strict (cpu.h); the lifter emits exactly those, never raw
 *   fpu_sw writes, except fldenv/fnstenv/fninit/fnsave/frstor.
 * ===================================================================== */
#define DW8_X87_REG_COUNT  8
#define DW8_FPU_ENV_MASK   0x473Fu   /* FCW + status bits fldenv/fnstenv move */

/* =====================================================================
 * 5. Dispatch entry points
 *
 * void dispatch(CPU *c, uint32_t target_va);
 *     Central dispatcher: lifted table -> IAT thunks -> COM thunks ->
 *     CRT overrides -> import shims. Sets up the call frame and returns
 *     through the guest ret convention.
 * void dispatch_jmp(CPU *c, uint32_t target_va);
 *     Tail-jump alias used by lifted switch tables / indirect jumps:
 *     same as dispatch but the guest stack is not balanced (no ret pops
 *     the frame).
 * Both are declared in cpu.h / dispatch.h; the signatures above are the
 * contract the IR layer must preserve when it rewrites call sites.
 * ===================================================================== */

/* =====================================================================
 * 6. Import / COM thunk signatures and synthetic VA ranges
 *
 * Guest import calls go through IAT slots at DW8_IAT_THUNK_BASE..
 * DW8_IAT_THUNK_END (0x0E000000..0x0E100000); each slot holds a synthetic
 * VA that dispatch() maps to a dw8_shim_fn. COM method calls go through
 * synthetic thunks at DW8_COM_THUNK_BASE..DW8_COM_THUNK_END
 * (0x0E100000..0x0E180000, 4 bytes per method id), built by
 * dw8_register_com_method / dw8_com_build_vtable into the COM arena.
 *
 * Shim contract: void shim(CPU *c) with guest arguments read from the
 * guest stack via DW8_ARG/DW8_ARG64 (return address at [esp], args at
 * esp+4+4n) and results returned via DW8_RET_STDCALL / DW8_RET_CDECL /
 * DW8_RET_THISCALL (which also pop the argument area). All shim
 * registration/resolution functions are declared in dispatch.h:
 *
 *   uint32_t dw8_register_import(const char *dll, const char *name, dw8_shim_fn fn);
 *   int      dw8_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va);
 *   uint32_t dw8_lookup_proc_address(const char *dll, const char *name);
 *   uint32_t dw8_register_com_method(const char *iface_name, const char *method_name, dw8_shim_fn fn);
 *   uint32_t dw8_com_build_vtable(const char *iface_name, const char *const *method_names,
 *                                 const dw8_shim_fn *fns, uint32_t count);
 *
 * The 32<->64 COM bridge (d3d9) wraps each guest COM call in a thunk that
 * marshals VARIANT/pointer arguments between the guest 32-bit ABI and the
 * host 64-bit interface; see runtime/win32/d3d9_bridge.c.
 * ===================================================================== */
#define DW8_SHIM_MAX_ARGS 16   /* guest stack args a shim may read (sanity bound) */

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_ABI_H */