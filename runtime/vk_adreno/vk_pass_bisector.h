#ifndef DW8_VK_PASS_BISECTOR_H
#define DW8_VK_PASS_BISECTOR_H

#include "vk_adreno_internal.h"
#include <cstdint>

namespace dw8::vk {

/* Fast-path check (single env init + atomic comparison; zero overhead when disabled) */
bool bisect_is_target_frame(const AdrenoBackend &b);

/* Called inside ensure_rendering_started() on target bisect frame */
void bisect_on_pass_begin(AdrenoBackend &b,
                          TextureObj *rt0,
                          TextureObj *ds,
                          uint32_t rt_count,
                          uint32_t rw,
                          uint32_t rh,
                          bool is_srgb_rt,
                          bool force_clear_rt,
                          bool force_clear_ds);

/* Called inside dw8_vk_clear() on target bisect frame */
void bisect_on_clear(AdrenoBackend &b, uint32_t flags, uint32_t color_argb, float z);

/* Called on each draw inside record_draw_common / draw path on target bisect frame */
void bisect_on_draw(AdrenoBackend &b, uint32_t vs_id, uint32_t ps_id, uint32_t vs_h32, uint32_t ps_h32);

/* Called right after vkCmdEndRendering inside end_rendering_if_active() */
void bisect_on_pass_end(AdrenoBackend &b);

/* Called inside dw8_vk_present_frame() when frame_num matches target bisect frame */
void bisect_on_present_finalize(AdrenoBackend &b, uint32_t frame_num, TextureObj *final_img);

/* Standalone helpers also usable for tests */
std::string bisect_disassemble_sm3(const uint32_t *bytecode, uint32_t count, int is_ps);
std::string bisect_disassemble_spv(const uint32_t *words, uint32_t word_count);

}  // namespace dw8::vk

#endif /* DW8_VK_PASS_BISECTOR_H */
