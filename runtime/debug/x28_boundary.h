/*
 * runtime/debug/x28_boundary.h
 *
 * Single authoritative AArch64 -ffixed-x28 boundary trampoline header (P-01):
 *   1) Non-x28 Host/JNI/Layer-0 -> -ffixed-x28 Runtime entry trampolines
 *      (dw8_x28_trampoline6/9/iif/touch + C host helpers + C++ X28Call).
 *      Define DW8_DEFINE_HOST_X28_TRAMPOLINES in exactly ONE non-x28 C TU
 *      (runtime/debug/dw8_bug_bundle.c) to emit the hidden AArch64 assembly
 *      thunks with zero reference to dw8_x28_base.
 *   2) -ffixed-x28 Runtime -> external Host/OS save/restore helpers
 *      (dw8_x28_enter_host / exit_host / reload_base / ensure_base /
 *       trampoline / call_guest / dispatch).
 *      Define DW8_DEFINE_RUNTIME_X28_HELPERS in runtime/core/dispatch.c after
 *      its runtime headers to emit the runtime-side helpers in one place.
 *
 * Layer 0 invariant: NEVER includes upper-layer headers.
 */
#ifndef DW8_X28_BOUNDARY_H
#define DW8_X28_BOUNDARY_H

#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#include <type_traits>
#endif

/* ============================================================================
 * Part A: Non-x28 Host / JNI / Layer-0 -> -ffixed-x28 Runtime Trampolines
 * ============================================================================ */
#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__)
uintptr_t dw8_x28_trampoline6(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5,
                              void *fn, void *mem_base);
uintptr_t dw8_x28_trampoline9(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5,
                              uintptr_t a6, uintptr_t a7, uintptr_t a8,
                              void *fn, void *mem_base);
void dw8_x28_trampoline_iif(int a0, int a1, float f0, void *fn, void *mem_base);
void dw8_x28_trampoline_touch(uint32_t xbtns, void *fn, void *mem_base,
                              float lx, float ly, float rx, float ry, float lt, float rt);
#endif

static inline uintptr_t dw8_x28_host_call1(void *fn, const void *arg0, void *mem_base) {
    if (!fn) return 0u;
#if defined(__aarch64__)
    if (mem_base != NULL) {
        return dw8_x28_trampoline6((uintptr_t)arg0, 0u, 0u, 0u, 0u, 0u, fn, mem_base);
    }
#else
    (void)mem_base;
#endif
    typedef int (*dw8_host_fn1_t)(const void *);
    return (uintptr_t)((dw8_host_fn1_t)fn)(arg0);
}

static inline uintptr_t dw8_x28_host_call2(void *fn, void *arg0, size_t arg1, void *mem_base) {
    if (!fn) return 0u;
#if defined(__aarch64__)
    if (mem_base != NULL) {
        return dw8_x28_trampoline6((uintptr_t)arg0, (uintptr_t)arg1, 0u, 0u, 0u, 0u, fn, mem_base);
    }
#else
    (void)mem_base;
#endif
    typedef int (*dw8_host_fn2_t)(void *, size_t);
    return (uintptr_t)((dw8_host_fn2_t)fn)(arg0, arg1);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#if defined(__aarch64__) && defined(DW8_DEFINE_HOST_X28_TRAMPOLINES)
#ifdef DW8_USE_FIXED_X28
#error "DW8_DEFINE_HOST_X28_TRAMPOLINES must be compiled WITHOUT -ffixed-x28"
#endif
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".hidden dw8_x28_trampoline6\n"
    ".global dw8_x28_trampoline6\n"
    ".type dw8_x28_trampoline6, %function\n"
    "dw8_x28_trampoline6:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x28, x7\n"
    "  blr x6\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline6, .-dw8_x28_trampoline6\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline9\n"
    ".global dw8_x28_trampoline9\n"
    ".type dw8_x28_trampoline9, %function\n"
    "dw8_x28_trampoline9:\n"
    "  hint #34\n"
    "  ldr x11, [sp, #0]\n"
    "  ldp x9, x10, [sp, #8]\n"
    "  sub sp, sp, #48\n"
    "  stp x29, x30, [sp, #16]\n"
    "  add x29, sp, #16\n"
    "  str x28, [sp, #32]\n"
    "  str x11, [sp, #0]\n"
    "  mov x28, x10\n"
    "  blr x9\n"
    "  ldr x28, [sp, #32]\n"
    "  ldp x29, x30, [sp, #16]\n"
    "  add sp, sp, #48\n"
    "  ret\n"
    ".size dw8_x28_trampoline9, .-dw8_x28_trampoline9\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline_iif\n"
    ".global dw8_x28_trampoline_iif\n"
    ".type dw8_x28_trampoline_iif, %function\n"
    "dw8_x28_trampoline_iif:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x28, x3\n"
    "  blr x2\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline_iif, .-dw8_x28_trampoline_iif\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline_touch\n"
    ".global dw8_x28_trampoline_touch\n"
    ".type dw8_x28_trampoline_touch, %function\n"
    "dw8_x28_trampoline_touch:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x9, x1\n"
    "  mov x28, x2\n"
    "  blr x9\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline_touch, .-dw8_x28_trampoline_touch\n"
);
#endif /* __aarch64__ && DW8_DEFINE_HOST_X28_TRAMPOLINES */

#ifdef __cplusplus
#if defined(__aarch64__) && defined(DW8_LINK_RUNTIME)
template <typename Fn>
inline auto X28Call(Fn fn) {
    using Ret = decltype(fn());
    uintptr_t r = dw8_x28_trampoline6(0, 0, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0>
inline auto X28Call(Fn fn, A0 a0) {
    using Ret = decltype(fn(a0));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, 0, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1>
inline auto X28Call(Fn fn, A0 a0, A1 a1) {
    using Ret = decltype(fn(a0, a1));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2) {
    using Ret = decltype(fn(a0, a1, a2));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2, typename A3>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2, A3 a3) {
    using Ret = decltype(fn(a0, a1, a2, a3));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      (uintptr_t)a3, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2, typename A3, typename A4>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2, A3 a3, A4 a4) {
    using Ret = decltype(fn(a0, a1, a2, a3, a4));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      (uintptr_t)a3, (uintptr_t)a4, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}
#else
template <typename Fn, typename... Args>
inline auto X28Call(Fn fn, Args... args) {
    return fn(args...);
}
#endif
#endif /* __cplusplus */

/* ============================================================================
 * Part B: -ffixed-x28 Runtime -> External Host/OS Save/Restore Helpers
 *         (instantiated once in runtime/core/dispatch.c)
 * ============================================================================ */
#if defined(__aarch64__) && defined(DW8_DEFINE_RUNTIME_X28_HELPERS)
DW8_NOINLINE uint64_t dw8_x28_enter_host(void) {
    uint64_t val = 0u;
    __asm__ volatile("mov %0, x28" : "=r"(val) :: "memory");
    return val;
}

DW8_NOINLINE void dw8_x28_exit_host(uint64_t saved_x28) {
    __asm__ volatile("mov x28, %0" :: "r"(saved_x28) : "memory");
}

DW8_NOINLINE void dw8_x28_reload_base(void) {
    uint8_t *base = g_dw8_mem_base;
    __asm__ volatile("mov x28, %0" :: "r"(base) : "memory");
}

DW8_NOINLINE void dw8_x28_ensure_base(void) {
    uint8_t *base = g_dw8_mem_base;
    if (DW8_LIKELY(base != NULL)) {
        uint8_t *cur = NULL;
        __asm__ volatile("mov %0, x28" : "=r"(cur));
        if (DW8_UNLIKELY(cur != base)) {
            __asm__ volatile("mov x28, %0" :: "r"(base) : "memory");
        }
    }
}

DW8_NOINLINE void dw8_x28_trampoline(void (*fn)(void *), void *arg) {
    uint64_t saved = dw8_x28_enter_host();
    dw8_x28_reload_base();
    if (fn) fn(arg);
    dw8_x28_exit_host(saved);
}

DW8_NOINLINE void dw8_x28_call_guest(dw8_lifted_fn fn, CPU *c) {
    uint64_t saved = dw8_x28_enter_host();
    dw8_x28_reload_base();
    if (fn) fn(c);
    dw8_x28_exit_host(saved);
}

DW8_NOINLINE void dw8_x28_dispatch(CPU *c, uint32_t target_va) {
    uint64_t saved = dw8_x28_enter_host();
    dw8_x28_reload_base();
    dispatch(c, target_va);
    dw8_x28_exit_host(saved);
}
#endif /* __aarch64__ && DW8_DEFINE_RUNTIME_X28_HELPERS */

#endif /* DW8_X28_BOUNDARY_H */
