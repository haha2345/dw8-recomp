/*
 * patches/dw8/dw8_crt_wpn_audio_patch.cpp
 *
 * Layer 3 (dw8_patches): Strong link-time overrides for Launch.exe CRT routines,
 * async audio event ring dead-actor guard, and weapon-attachment node pool
 * concurrency/overflow guards (14 strong L_XXXXXXXX overrides total).
 *
 * Replaces all legacy -Wl,--wrap=L_... linker flags, L_*_orig symbols, and
 * runtime dw8_register_hook() registrations from runtime/win32/kernel32_shim.c.
 */
#include "../../runtime/core/cpu.h"
#include "../../runtime/core/dispatch.h"
#include "../../runtime/core/dw8_abi.h"
#include "../../runtime/core/mem.h"
#include "../../runtime/hooks/dw8_hooks.h"
#include "../../runtime/x86_librecomp/x86_function.hpp"

#include <pthread.h>
#include <cstdint>
#include <cstring>

extern "C" {
void *dw8_neon_memcpy(void *dst, const void *src, size_t len);
void *dw8_neon_memmove(void *dst, const void *src, size_t len);
void *dw8_neon_memset(void *dst, int val, size_t len);

void __imp__L_005B1DD0(CPU *c);
void __imp__L_005B3A90(CPU *c);
void __imp__L_005B3910(CPU *c);
void __imp__L_007E9D00(CPU *c);
void __imp__L_008AEFA0(CPU *c);
void __imp__L_008B0500(CPU *c);
void __imp__L_0086BBF0(CPU *c);
void __imp__L_0086BAF0(CPU *c);
void __imp__L_0086BA50(CPU *c);
void __imp__L_0083B450(CPU *c);
void __imp__L_008B8410(CPU *c);
void __imp__L_008B8C00(CPU *c);
void __imp__L_0086BC90(CPU *c);
void __imp__L_008A89A0(CPU *c);
}

namespace {

/* ============================================================================
 * 1. Native/NEON CRT memcpy/memmove/memset (__cdecl, marshaled via x86_function.hpp)
 * ============================================================================ */

x86::GuestPtr<uint8_t> host_crt_memmove_common(x86::GuestPtr<uint8_t> dst,
                                               x86::GuestPtr<const uint8_t> src,
                                               uint32_t len) noexcept {
    if (len > 0u && dst && src &&
        dw8_mem_check_guest_range(static_cast<uint64_t>(dst.raw()), static_cast<uint64_t>(len)) == 0 &&
        dw8_mem_check_guest_range(static_cast<uint64_t>(src.raw()), static_cast<uint64_t>(len)) == 0) {
        uint8_t *base = reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR);
        dw8_neon_memmove(dst.get(base), src.get_const(base), static_cast<size_t>(len));
    }
    return dst;
}

x86::GuestPtr<uint8_t> host_crt_memset(x86::GuestPtr<uint8_t> dst,
                                       uint32_t val,
                                       uint32_t len) noexcept {
    if (len > 0u && dst &&
        dw8_mem_check_guest_range(static_cast<uint64_t>(dst.raw()), static_cast<uint64_t>(len)) == 0) {
        uint8_t *base = reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR);
        dw8_neon_memset(dst.get(base), static_cast<int>(val & 0xFFu), static_cast<size_t>(len));
    }
    return dst;
}

/* ============================================================================
 * 2. Async Audio/Anim Event Ring Dead-Actor Guard (0x007E9D00)
 * ============================================================================ */

void wrap_audio_evt_queue_drain(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (!g_dw8_force_orig) {
        const uint32_t q_va = c->esi;
        if (q_va >= 0x10000u && dw8_mem_check_guest_range(static_cast<uint64_t>(q_va), 0x48u) == 0) {
            const uint32_t buf   = rd32(q_va + 0x38u);
            const int32_t  cap_s = static_cast<int32_t>(rd32(q_va + 0x3Cu));
            const uint32_t cnt   = rd32(q_va + 0x40u);
            const uint32_t idx   = rd32(q_va + 0x44u);
            if (cap_s > 0 && cap_s <= 65536 && cnt > 0u && buf >= 0x10000u) {
                const uint32_t cap = static_cast<uint32_t>(cap_s);
                if (dw8_mem_check_guest_range(static_cast<uint64_t>(buf),
                                              static_cast<uint64_t>(cap) * 12ULL) == 0) {
                    const uint32_t lim = (cnt < cap) ? cnt : cap;
                    for (uint32_t k = 0u; k < lim; ++k) {
                        const uint32_t slot = (idx + k) % cap;
                        const uint32_t ent  = buf + slot * 12u;
                        if (rd32(ent + 8u) != 5u) continue;
                        const uint32_t actor_va = rd32(ent);
                        int alive = 0;
                        if (actor_va >= 0x10000u &&
                            dw8_mem_check_guest_range(static_cast<uint64_t>(actor_va), 0x20u) == 0 &&
                            (rd32(actor_va + 0x18u) & 3u) != 0u) {
                            const uint32_t ctrl_va = rd32(actor_va + 0x0Cu);
                            if (ctrl_va >= 0x10000u &&
                                dw8_mem_check_guest_range(static_cast<uint64_t>(ctrl_va), 4u) == 0) {
                                const uint32_t vtbl_va = rd32(ctrl_va);
                                if (vtbl_va >= 0x00400000u &&
                                    dw8_mem_check_guest_range(static_cast<uint64_t>(vtbl_va), 8u) == 0) {
                                    alive = 1;
                                }
                            }
                        }
                        if (!alive) {
                            /* cmd > 5 is cleanly skipped at 0x007E9DAD (cmp edi, 5; ja 0x7e9d53) */
                            wr32(ent + 8u, 6u);
                        }
                    }
                }
            }
        }
    }
    orig_fn(c);
}

/* ============================================================================
 * 3. Weapon-Attachment 0x64-Byte Node Pool Concurrency & Overflow Guards
 * ============================================================================ */

constexpr uint32_t kWpnPoolMaxOverflow = 8192u;
pthread_mutex_t    g_wpn_pool_mtx      = PTHREAD_MUTEX_INITIALIZER;
thread_local int   g_tls_in_wpn_pool   = 0;
uint32_t           g_wpn_overflow_nodes[kWpnPoolMaxOverflow];
uint32_t           g_wpn_overflow_count = 0u;
uint32_t           g_wpn_overflow_owner = 0u;

void wpn_pool_free_overflow_locked() noexcept {
    for (uint32_t i = 0u; i < g_wpn_overflow_count; ++i) {
        if (g_wpn_overflow_nodes[i] != 0u) {
            dw8_heap_free(g_wpn_overflow_nodes[i]);
            g_wpn_overflow_nodes[i] = 0u;
        }
    }
    g_wpn_overflow_count = 0u;
    g_wpn_overflow_owner = 0u;
}

uint32_t wpn_pool_lookup_active_va() noexcept {
    if (dw8_mem_check_guest_range(0x00AAEE10ULL, 4u) != 0) return 0u;
    const uint32_t mgr_va = rd32(0x00AAEE10u);
    return (mgr_va >= 0x10000u) ? (mgr_va + 0x18D98u) : 0u;
}

void wpn_pool_ensure_free_nodes_locked(uint32_t pool_va, uint32_t min_free) noexcept {
    if (pool_va < 0x10000u ||
        dw8_mem_check_guest_range(static_cast<uint64_t>(pool_va), 0x6B50u) != 0 ||
        rd32(pool_va + 0x6AACu) != 0x00A20A8Cu) {
        return;
    }
    if (g_wpn_overflow_owner != 0u && g_wpn_overflow_owner != pool_va) {
        wpn_pool_free_overflow_locked();
    }
    uint32_t free_cnt = 0u;
    uint32_t prev_va = 0u;
    uint32_t cur_va = rd32(pool_va + 0x6A90u);
    while (cur_va != 0u && free_cnt < min_free) {
        if (cur_va < 0x10000u ||
            dw8_mem_check_guest_range(static_cast<uint64_t>(cur_va), 0x64u) != 0) {
            if (prev_va == 0u) wr32(pool_va + 0x6A90u, 0u);
            else wr32(prev_va, 0u);
            break;
        }
        prev_va = cur_va;
        cur_va = rd32(cur_va);
        free_cnt++;
    }
    while (free_cnt < min_free && g_wpn_overflow_count < kWpnPoolMaxOverflow) {
        const uint32_t ov = dw8_heap_alloc(0x80u, 1);
        if (ov == 0u) break;
        const uint32_t head = rd32(pool_va + 0x6A90u);
        wr32(ov, head);
        wr32(pool_va + 0x6A90u, ov);
        g_wpn_overflow_owner = pool_va;
        g_wpn_overflow_nodes[g_wpn_overflow_count++] = ov;
        free_cnt++;
    }
}

void wpn_pool_simple_guard(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (g_dw8_force_orig || g_tls_in_wpn_pool) {
        orig_fn(c);
        return;
    }
    pthread_mutex_lock(&g_wpn_pool_mtx);
    g_tls_in_wpn_pool = 1;
    orig_fn(c);
    g_tls_in_wpn_pool = 0;
    pthread_mutex_unlock(&g_wpn_pool_mtx);
}

void wpn_pool_alloc_caller_guard(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (g_dw8_force_orig) {
        orig_fn(c);
        return;
    }
    int locked_here = 0;
    if (!g_tls_in_wpn_pool) {
        pthread_mutex_lock(&g_wpn_pool_mtx);
        g_tls_in_wpn_pool = 1;
        locked_here = 1;
    }
    wpn_pool_ensure_free_nodes_locked(wpn_pool_lookup_active_va(), 32u);
    orig_fn(c);
    if (locked_here) {
        g_tls_in_wpn_pool = 0;
        pthread_mutex_unlock(&g_wpn_pool_mtx);
    }
}

void wpn_pool_pop_guard(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (g_dw8_force_orig) {
        orig_fn(c);
        return;
    }
    int locked_here = 0;
    if (!g_tls_in_wpn_pool) {
        pthread_mutex_lock(&g_wpn_pool_mtx);
        g_tls_in_wpn_pool = 1;
        locked_here = 1;
    }
    wpn_pool_ensure_free_nodes_locked(c->ecx, 16u);
    orig_fn(c);
    if (locked_here) {
        g_tls_in_wpn_pool = 0;
        pthread_mutex_unlock(&g_wpn_pool_mtx);
    }
}

void wpn_pool_reset_edi_guard(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (g_dw8_force_orig) {
        orig_fn(c);
        return;
    }
    int locked_here = 0;
    if (!g_tls_in_wpn_pool) {
        pthread_mutex_lock(&g_wpn_pool_mtx);
        g_tls_in_wpn_pool = 1;
        locked_here = 1;
    }
    const uint32_t pool_va = c->edi;
    orig_fn(c);
    if (g_wpn_overflow_count > 0u &&
        (g_wpn_overflow_owner == 0u || g_wpn_overflow_owner == pool_va)) {
        wpn_pool_free_overflow_locked();
    }
    if (locked_here) {
        g_tls_in_wpn_pool = 0;
        pthread_mutex_unlock(&g_wpn_pool_mtx);
    }
}

void wpn_pool_dtor_stack_guard(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    if (g_dw8_force_orig) {
        orig_fn(c);
        return;
    }
    int locked_here = 0;
    if (!g_tls_in_wpn_pool) {
        pthread_mutex_lock(&g_wpn_pool_mtx);
        g_tls_in_wpn_pool = 1;
        locked_here = 1;
    }
    uint32_t pool_va = 0u;
    if (dw8_mem_check_guest_range(static_cast<uint64_t>(c->esp) + 4ULL, 4u) == 0) {
        pool_va = rd32(c->esp + 4u);
    }
    orig_fn(c);
    if (g_wpn_overflow_count > 0u &&
        (g_wpn_overflow_owner == 0u || pool_va == 0u || g_wpn_overflow_owner == pool_va)) {
        wpn_pool_free_overflow_locked();
    }
    if (locked_here) {
        g_tls_in_wpn_pool = 0;
        pthread_mutex_unlock(&g_wpn_pool_mtx);
    }
}

} /* namespace */

/* ---- Strong L_XXXXXXXX Symbol Exports (14 overrides) ---- */

extern "C" AOT_HOOK_STRONG_EXPORT void L_005B1DD0(CPU *c) {
    if (DW8_UNLIKELY(g_dw8_force_orig != 0u || x86::detail::is_hook_disabled_env("crt_memcpy"))) {
        __imp__L_005B1DD0(c);
        return;
    }
    x86::GuestToHostThunk<x86::X86CC::Cdecl, &host_crt_memmove_common>(
        c, reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR));
}

extern "C" AOT_HOOK_STRONG_EXPORT void L_005B3A90(CPU *c) {
    if (DW8_UNLIKELY(g_dw8_force_orig != 0u || x86::detail::is_hook_disabled_env("crt_memmove"))) {
        __imp__L_005B3A90(c);
        return;
    }
    x86::GuestToHostThunk<x86::X86CC::Cdecl, &host_crt_memmove_common>(
        c, reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR));
}

extern "C" AOT_HOOK_STRONG_EXPORT void L_005B3910(CPU *c) {
    if (DW8_UNLIKELY(g_dw8_force_orig != 0u || x86::detail::is_hook_disabled_env("crt_memset"))) {
        __imp__L_005B3910(c);
        return;
    }
    x86::GuestToHostThunk<x86::X86CC::Cdecl, &host_crt_memset>(
        c, reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR));
}

extern "C" void dw8_crt_neon_memcpy(CPU *c)  { L_005B1DD0(c); }
extern "C" void dw8_crt_neon_memmove(CPU *c) { L_005B3A90(c); }
extern "C" void dw8_crt_neon_memset(CPU *c)  { L_005B3910(c); }

X86_PASSTHROUGH_HOOK_TOGGLEABLE(007E9D00, audio_cmd5_dead_actor_guard, wrap_audio_evt_queue_drain)

X86_PASSTHROUGH_HOOK_TOGGLEABLE(008AEFA0, weapon_model_pool_guard, wpn_pool_alloc_caller_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(008B0500, weapon_model_pool_guard, wpn_pool_alloc_caller_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0086BBF0, weapon_model_pool_guard, wpn_pool_pop_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0086BAF0, weapon_model_pool_guard, wpn_pool_simple_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0086BA50, weapon_model_pool_guard, wpn_pool_simple_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0083B450, weapon_model_pool_guard, wpn_pool_simple_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(008B8410, weapon_model_pool_guard, wpn_pool_simple_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(008B8C00, weapon_model_pool_guard, wpn_pool_simple_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0086BC90, weapon_model_pool_guard, wpn_pool_reset_edi_guard)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(008A89A0, weapon_model_pool_guard, wpn_pool_dtor_stack_guard)

/* LeaveCriticalSection pre-drain callback for return site 0x00884BD8 */
extern "C" void dw8_patch_on_leave_cs(CPU *c, uint32_t ret_va) {
    if (ret_va != 0x00884BD8u) return;
    if (g_dw8_force_orig || dw8_hook_is_disabled("weapon_model_pool_guard")) return;
    if (c->esp < 0x10100u ||
        dw8_mem_check_guest_range(static_cast<uint64_t>(c->esp) - 128ULL, 144u) != 0) {
        return;
    }
    const uint32_t caller_ret = rd32(c->esp + 12u);
    if (caller_ret != 0x00797454u &&
        caller_ret != 0x00796E1Bu &&
        caller_ret != 0x007973CCu) {
        return;
    }
    const uint32_t pool_va = rd32(c->esp + 4u);
    if (pool_va < 0x10000u ||
        dw8_mem_check_guest_range(static_cast<uint64_t>(pool_va), 0x6B50u) != 0 ||
        rd32(pool_va + 0x6AACu) != 0x00A20A8Cu) {
        return;
    }
    int has_retired = 0;
    for (uint32_t bi = 0u; bi < 6u; ++bi) {
        if (rd32(pool_va + 0x6AE0u + bi * 0x10u) != 0u) {
            has_retired = 1;
            break;
        }
    }
    if (!has_retired) return;

    int locked_here = 0;
    if (!g_tls_in_wpn_pool) {
        pthread_mutex_lock(&g_wpn_pool_mtx);
        g_tls_in_wpn_pool = 1;
        locked_here = 1;
    }
    CPU saved = *c;
    wr32(pool_va + 0x6B40u, saved.ebx);
    wr32(pool_va + 0x6B44u, saved.edi);
    c->esp = (saved.esp - 96u) & ~15u;
    push32(c, 0u);
    push32(c, pool_va);
    push32(c, 0u);
    __imp__L_0086BAF0(c);
    *c = saved;
    if (locked_here) {
        g_tls_in_wpn_pool = 0;
        pthread_mutex_unlock(&g_wpn_pool_mtx);
    }
}
