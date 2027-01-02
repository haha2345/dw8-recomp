/*
 * patches/dw8/dw8_ktgl_engine_patch.cpp
 *
 * Layer 3 (dw8_patches): Strong link-time overrides for the 8 KTGL render-pass
 * and quality initializer boundaries plus the 16:10 Vert+ camera projection
 * builder (L_00515A60).
 *
 * Replaces all legacy DW8_WEAK_ORIG L_*_orig symbols, dw8_register_hook(),
 * and dw8_resolve_hook() dispatches from runtime/ktgl_hook/ktgl_hook.cpp.
 */
#include "../../runtime/core/cpu.h"
#include "../../runtime/core/dispatch.h"
#include "../../runtime/core/dw8_abi.h"
#include "../../runtime/core/mem.h"
#include "../../runtime/debug/x28_boundary.h"
#include "../../runtime/hooks/dw8_hooks.h"
#include "../../runtime/ktgl_hook/ktgl_hook.h"
#include "../../runtime/vk_adreno/vk_adreno_backend.h"
#include "../../runtime/x86_librecomp/x86_function.hpp"

#include <cstdint>

extern "C" {
void dw8_ktgl_internal_clear_hex_dof_active(void);
int  dw8_ktgl_internal_try_replace_hex_dof(void);
void dw8_ktgl_internal_enforce_ultra_quality(void);
void dw8_ktgl_internal_cam_persp_pre(CPU *c);

void __imp__L_0047E450(CPU *c);
void __imp__L_0047CCA0(CPU *c);
void __imp__L_00551BC0(CPU *c);
void __imp__L_0047D760(CPU *c);
void __imp__L_00546890(CPU *c);
void __imp__L_0054C060(CPU *c);
void __imp__L_00820100(CPU *c);
void __imp__L_009B7620(CPU *c);
void __imp__L_00515A60(CPU *c);
}

namespace {

void wrap_ktgl_shadow_lsp(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_SHADOW_LSP);
    orig_fn(c);
}

void wrap_ktgl_model_gbuffer(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
    orig_fn(c);
}

void wrap_ktgl_effect(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_EFFECT);
    orig_fn(c);
}

void wrap_ktgl_post_effect(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
    orig_fn(c);
    dw8_ktgl_internal_clear_hex_dof_active();
}

/* 0x0054C060 (CPostEffectFunctorRenderHexDOFBase@ktgl slot 7) is __thiscall with `ret 0xc`.
 * GuestToHostThunk<X86CC::Thiscall> reads ECX + 3x4B stack args, sets EAX=1, and pops 16B. */
uint32_t host_hex_dof_fast_replace(x86::GuestPtr<void> /*self*/,
                                   uint32_t /*arg0*/,
                                   uint32_t /*arg1*/,
                                   uint32_t /*arg2*/) noexcept {
    return 1u;
}

void wrap_ktgl_ui_2d(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
    orig_fn(c);
}

void wrap_ktgl_ultra_lod(CPU *c, void (*orig_fn)(CPU *)) noexcept {
    orig_fn(c);
    dw8_ktgl_internal_enforce_ultra_quality();
}

} /* namespace */

/* ---- Strong L_XXXXXXXX Symbol Exports (8 KTGL engine hooks + L_00515A60) ---- */

X86_PASSTHROUGH_HOOK_TOGGLEABLE(0047E450, KTGL_SHADOW_LSP,      wrap_ktgl_shadow_lsp)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0047CCA0, KTGL_MODEL_GBUFFER,   wrap_ktgl_model_gbuffer)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(00551BC0, KTGL_MODEL_GBUFFER,   wrap_ktgl_model_gbuffer)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(0047D760, KTGL_EFFECT,          wrap_ktgl_effect)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(00546890, KTGL_POST_EFFECT,     wrap_ktgl_post_effect)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(00820100, KTGL_UI_2D,           wrap_ktgl_ui_2d)
X86_PASSTHROUGH_HOOK_TOGGLEABLE(009B7620, KTGL_ULTRA_LOD_CROWD, wrap_ktgl_ultra_lod)

extern "C" AOT_HOOK_STRONG_EXPORT void L_0054C060(CPU *c) {
    if (x86::detail::is_hook_disabled_env("KTGL_HEX_DOF")) {
        __imp__L_0054C060(c);
        return;
    }
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
    if (dw8_ktgl_internal_try_replace_hex_dof()) {
        if (c && g_dw8_mem_base) {
            x86::GuestToHostThunk<x86::X86CC::Thiscall, &host_hex_dof_fast_replace>(
                c, reinterpret_cast<uint8_t *>(DW8_MEM_BASE_PTR));
        } else if (c) {
            c->eax = 1u;
            c->esp += 16u;
        }
        return;
    }
    __imp__L_0054C060(c);
}

extern "C" AOT_HOOK_STRONG_EXPORT void L_00515A60(CPU *c) {
    if (!c || !g_dw8_mem_base) return;
    dw8_ktgl_internal_cam_persp_pre(c);
    __imp__L_00515A60(c);
}

extern "C" void dw8_ktgl_cam_persp_wrapper(CPU *c) {
    L_00515A60(c);
}

/* ---- x28-safe RHI callback adapters for non-x28 w32_modern -> -ffixed-x28 dw8_patches ---- */
namespace {

int ktgl_rhi_init_x28_safe(void) {
#if defined(__aarch64__)
    if (g_dw8_mem_base != nullptr) {
        return static_cast<int>(dw8_x28_trampoline6(
            0u, 0u, 0u, 0u, 0u, 0u,
            reinterpret_cast<void *>(&dw8_ktgl_hook_init),
            static_cast<void *>(g_dw8_mem_base)));
    }
#endif
    return dw8_ktgl_hook_init();
}

void ktgl_rhi_begin_frame_x28_safe(uint32_t out_w, uint32_t out_h) {
#if defined(__aarch64__)
    if (g_dw8_mem_base != nullptr) {
        (void)dw8_x28_trampoline6(
            static_cast<uintptr_t>(out_w),
            static_cast<uintptr_t>(out_h),
            0u, 0u, 0u, 0u,
            reinterpret_cast<void *>(&dw8_ktgl_begin_frame),
            static_cast<void *>(g_dw8_mem_base));
        return;
    }
#endif
    dw8_ktgl_begin_frame(out_w, out_h);
}

dw8_rhi_pass_kind_t ktgl_rhi_get_pass_safe(void) {
    return static_cast<dw8_rhi_pass_kind_t>(dw8_ktgl_get_current_pass());
}

const dw8_rhi_shader_const_view_t *ktgl_rhi_get_consts_safe(void) {
    return reinterpret_cast<const dw8_rhi_shader_const_view_t *>(dw8_ktgl_get_const_state());
}

constexpr uint32_t DW8_FRAME_STEP_GUEST_ADDR    = 0x00AB9A90u;
constexpr uint32_t DW8_FRAME_STEP_CUTSCENE_ADDR = 0x00ABBAB8u;

int ktgl_rhi_read_frame_step_x28_safe(uint32_t *out_step, uint32_t *out_cutscene) {
    if (!out_step || !out_cutscene || !g_dw8_mem_base) return 0;
#if defined(__aarch64__)
    if (!dw8_x28_trampoline6(
            static_cast<uintptr_t>(DW8_FRAME_STEP_GUEST_ADDR),
            4u, 0u, 0u, 0u, 0u,
            reinterpret_cast<void *>(&dw8_mem_is_committed),
            static_cast<void *>(g_dw8_mem_base)) ||
        !dw8_x28_trampoline6(
            static_cast<uintptr_t>(DW8_FRAME_STEP_CUTSCENE_ADDR),
            4u, 0u, 0u, 0u, 0u,
            reinterpret_cast<void *>(&dw8_mem_is_committed),
            static_cast<void *>(g_dw8_mem_base))) {
        return 0;
    }
#else
    if (!dw8_mem_is_committed(DW8_FRAME_STEP_GUEST_ADDR, 4u) ||
        !dw8_mem_is_committed(DW8_FRAME_STEP_CUTSCENE_ADDR, 4u)) {
        return 0;
    }
#endif
    std::memcpy(out_step, g_dw8_mem_base + DW8_FRAME_STEP_GUEST_ADDR, 4u);
    std::memcpy(out_cutscene, g_dw8_mem_base + DW8_FRAME_STEP_CUTSCENE_ADDR, 4u);
    return 1;
}

void ktgl_rhi_write_frame_step_x28_safe(uint32_t next_step) {
    if (!g_dw8_mem_base) return;
#if defined(__aarch64__)
    if (!dw8_x28_trampoline6(
            static_cast<uintptr_t>(DW8_FRAME_STEP_GUEST_ADDR),
            4u, 0u, 0u, 0u, 0u,
            reinterpret_cast<void *>(&dw8_mem_is_committed),
            static_cast<void *>(g_dw8_mem_base))) {
        return;
    }
#else
    if (!dw8_mem_is_committed(DW8_FRAME_STEP_GUEST_ADDR, 4u)) return;
#endif
    std::memcpy(g_dw8_mem_base + DW8_FRAME_STEP_GUEST_ADDR, &next_step, 4u);
}

struct KtglX28SafeRhiInstaller {
    KtglX28SafeRhiInstaller() {
        static const dw8_rhi_engine_callbacks_t kSafeCbs = {
            ktgl_rhi_init_x28_safe,
            dw8_ktgl_hook_shutdown,
            ktgl_rhi_begin_frame_x28_safe,
            dw8_ktgl_end_frame,
            ktgl_rhi_get_pass_safe,
            dw8_ktgl_is_ui_pass,
            dw8_ktgl_is_hex_dof_active,
            dw8_ktgl_notify_draw,
            dw8_ktgl_on_set_transform,
            dw8_ktgl_const_set_vs_f,
            dw8_ktgl_const_set_ps_f,
            dw8_ktgl_const_set_vs_i,
            dw8_ktgl_const_set_ps_i,
            dw8_ktgl_const_set_vs_b,
            dw8_ktgl_const_set_ps_b,
            ktgl_rhi_get_consts_safe,
            dw8_ktgl_coalesce_dirty_constants,
            ktgl_rhi_read_frame_step_x28_safe,
            ktgl_rhi_write_frame_step_x28_safe,
        };
        dw8_vk_register_engine_callbacks(&kSafeCbs);
    }
} g_ktgl_x28_safe_rhi_installer;

} /* namespace */
