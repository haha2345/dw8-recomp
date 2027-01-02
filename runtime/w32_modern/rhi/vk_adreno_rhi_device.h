/*
 * runtime/w32_modern/rhi/vk_adreno_rhi_device.h
 *
 * Concrete Adreno 840 (TB323FU) RenderDevice & RenderCommandList implementation
 * backing aot::rhi::RenderDevice on top of vk_adreno (M-02).
 *
 * Layer 1 (w32_modern) invariant: zero cpu.h, dispatch.h, dw8_abi.h, or game headers.
 */
#ifndef DW8_W32_MODERN_VK_ADRENO_RHI_DEVICE_H
#define DW8_W32_MODERN_VK_ADRENO_RHI_DEVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include "aot_thin_rhi.hpp"

namespace aot::rhi {

struct VkAdrenoRhiDiagnostics {
    uint64_t passes_begun;
    uint64_t lrz_fast_clear_passes;
    uint64_t transient_dont_care_stores;
    uint64_t tile_bind_in_pass_rejected;
    uint64_t push_constant_updates;
    uint64_t pipelines_registered;
    uint64_t base_spirv_modules;
    uint32_t last_push_constant_bytes;
    bool     stage1_tile_heap_locked_off;
};

void get_vk_adreno_rhi_diagnostics(VkAdrenoRhiDiagnostics* out) noexcept;
void reset_vk_adreno_rhi_diagnostics() noexcept;

} // namespace aot::rhi

extern "C" {
#endif

/* C-callable self-check / smoke probe for w32_modern thin RHI binding */
int dw8_w32_rhi_self_check(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_W32_MODERN_VK_ADRENO_RHI_DEVICE_H */
