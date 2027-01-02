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
#include "../../runtime/hooks/dw8_hooks.h"
#include "../../runtime/ktgl_hook/ktgl_hook.h"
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
