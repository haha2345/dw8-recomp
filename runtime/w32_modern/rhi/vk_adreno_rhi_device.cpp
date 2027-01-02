/*
 * runtime/w32_modern/rhi/vk_adreno_rhi_device.cpp
 *
 * Concrete Adreno 840 (Lenovo Legion Y700 Gen 5 TB323FU) implementation of
 * aot::rhi::RenderDevice and aot::rhi::RenderCommandList over vk_adreno (M-02).
 *
 * Enforces Stage 1 hardware invariants:
 *   - 64-byte Push Constants contract (kPushConstantBytes == 64)
 *   - Explicit TBDR LoadAction / StoreAction tracking & LRZ fast-clear (0.0f / 1.0f)
 *   - VUID-vkCmdBindTileMemoryQCOM-renderpass scope guard (must be outside active pass)
 *   - Stage 1 pure FP32 baseline: VK_QCOM_tile_memory_heap locked OFF until Stage 2
 *   - Single-entry <20.0 ms surface hot-recovery via dw8_vk_hot_recover_swapchain
 *   - Zero cpu.h, dispatch.h, dw8_abi.h, or game-patch header dependencies
 */
#include "vk_adreno_rhi_device.h"
#include "../../vk_adreno/vk_adreno_backend.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace aot::rhi {

namespace {

constexpr uint32_t kD3DClearTarget  = 0x00000001u;
constexpr uint32_t kD3DClearZBuffer = 0x00000002u;
constexpr uint32_t kD3DClearStencil = 0x00000004u;
constexpr uint32_t kD3DPTTriangleList = 4u;

uint32_t pack_argb8(const float rgba[4]) noexcept {
    auto clamp_u8 = [](float v) -> uint32_t {
        if (!(v > 0.0f)) return 0u;
        if (v >= 1.0f) return 255u;
        return static_cast<uint32_t>(v * 255.0f + 0.5f);
    };
    const uint32_t r = clamp_u8(rgba[0]);
    const uint32_t g = clamp_u8(rgba[1]);
    const uint32_t b = clamp_u8(rgba[2]);
    const uint32_t a = clamp_u8(rgba[3]);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

uint64_t hash_pipeline_key(const GraphicsPipelineKey& key) noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto mix_u64 = [&h](uint64_t v) noexcept {
        for (int i = 0; i < 8; ++i) {
            h ^= (v & 0xFFu);
            h *= 1099511628211ULL;
            v >>= 8;
        }
    };
    mix_u64((static_cast<uint64_t>(key.vs.id) << 32) | key.ps.id);
    mix_u64((static_cast<uint64_t>(key.color_count) << 32) | static_cast<uint32_t>(key.depth_format));
    for (uint32_t i = 0; i < key.color_count && i < 4u; ++i) {
        mix_u64(static_cast<uint64_t>(key.color_formats[i]));
    }
    mix_u64(key.blend_state_hash);
    mix_u64(key.depth_stencil_hash);
    mix_u64(key.raster_state_hash);
    mix_u64(key.spec_count);
    if (key.spec_entries && key.spec_count > 0u) {
        for (uint32_t i = 0; i < key.spec_count; ++i) {
            mix_u64((static_cast<uint64_t>(key.spec_entries[i].constant_id) << 32) |
                    key.spec_entries[i].value_u32);
        }
    }
    return h;
}

struct RegisteredSpirv {
    uint64_t              hash64 = 0;
    std::vector<uint32_t> words;
};

struct RegisteredPso {
    ShaderHandle                vs{};
    ShaderHandle                ps{};
    std::vector<SpecConstantEntry> specs;
    Format                      depth_format = Format::Unknown;
    uint32_t                    color_count = 1;
};

struct DiagCounters {
    std::atomic<uint64_t> passes_begun{0};
    std::atomic<uint64_t> lrz_fast_clear_passes{0};
    std::atomic<uint64_t> transient_dont_care_stores{0};
    std::atomic<uint64_t> tile_bind_in_pass_rejected{0};
    std::atomic<uint64_t> push_constant_updates{0};
    std::atomic<uint64_t> pipelines_registered{0};
    std::atomic<uint64_t> base_spirv_modules{0};
    std::atomic<uint32_t> last_push_constant_bytes{0};
};

DiagCounters g_diag;

class VkAdrenoRenderDevice;

class VkAdrenoRenderCommandList final : public RenderCommandList {
public:
    explicit VkAdrenoRenderCommandList(VkAdrenoRenderDevice& owner) noexcept : owner_(owner) {}

    void reset_for_frame(uint32_t frame_index) noexcept {
        in_pass_ = false;
        tile_heap_bound_ = false;
        frame_index_ = frame_index;
        bound_pso_ = {};
        std::memset(push_constants_64b_, 0, sizeof(push_constants_64b_));
    }

    void bind_tile_memory_heap(bool enable_on_chip_heap) noexcept override {
        /* VUID-vkCmdBindTileMemoryQCOM-renderpass: illegal inside an active render pass */
        if (in_pass_) {
            g_diag.tile_bind_in_pass_rejected.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        /* Stage 1 hardware baseline keeps VK_QCOM_tile_memory_heap gated OFF */
        (void)enable_on_chip_heap;
        tile_heap_bound_ = false;
    }

    void begin_pass(const RenderPassDesc& desc) noexcept override {
        if (in_pass_) {
            end_pass();
        }
        in_pass_ = true;
        active_pass_ = desc;
        g_diag.passes_begun.fetch_add(1u, std::memory_order_relaxed);

        uint32_t clear_flags = 0u;
        uint32_t clear_argb  = 0xFF000000u;
        float    clear_z     = 1.0f;
        uint32_t clear_s     = 0u;

        const uint32_t rt_cnt = (desc.color_count <= 4u) ? desc.color_count : 4u;
        for (uint32_t i = 0; i < rt_cnt; ++i) {
            if (desc.colors[i].store_op == StoreAction::DontCare) {
                g_diag.transient_dont_care_stores.fetch_add(1u, std::memory_order_relaxed);
            }
            if (dw8_vk_is_active() && desc.colors[i].texture.id != 0u) {
                (void)dw8_vk_set_render_target(i, desc.colors[i].texture.id);
            }
            if (i == 0u && desc.colors[i].load_op == LoadAction::Clear) {
                clear_flags |= kD3DClearTarget;
                clear_argb = pack_argb8(desc.colors[i].clear_rgba);
            }
        }

        if (desc.has_depth) {
            if (desc.depth.depth_store_op == StoreAction::DontCare) {
                g_diag.transient_dont_care_stores.fetch_add(1u, std::memory_order_relaxed);
            }
            if (dw8_vk_is_active()) {
                (void)dw8_vk_set_depth_stencil(desc.depth.texture.id);
            }
            if (desc.depth.depth_load_op == LoadAction::Clear) {
                /* Adreno 840 tu_lrz.cc fast-clear requires exact 0.0f or 1.0f */
                const float dz = (desc.depth.clear_depth <= 0.5f) ? 0.0f : 1.0f;
                if (desc.depth.clear_depth == 0.0f || desc.depth.clear_depth == 1.0f) {
                    g_diag.lrz_fast_clear_passes.fetch_add(1u, std::memory_order_relaxed);
                }
                clear_z = dz;
                clear_flags |= kD3DClearZBuffer;
            }
            if (desc.depth.stencil_load_op == LoadAction::Clear) {
                clear_s = desc.depth.clear_stencil;
                clear_flags |= kD3DClearStencil;
            }
        }

        if (clear_flags != 0u && dw8_vk_is_active()) {
            (void)dw8_vk_clear(0u, nullptr, clear_flags, clear_argb, clear_z, clear_s);
        }
    }

    void end_pass() noexcept override {
        in_pass_ = false;
    }

    void bind_pipeline(PipelineHandle pso) noexcept override;

    void set_push_constants(const void* data_64b, uint32_t size_bytes) noexcept override {
        if (!data_64b || size_bytes == 0u || size_bytes > kPushConstantBytes) {
            return;
        }
        std::memcpy(push_constants_64b_, data_64b, size_bytes);
        g_diag.last_push_constant_bytes.store(size_bytes, std::memory_order_relaxed);
        g_diag.push_constant_updates.fetch_add(1u, std::memory_order_relaxed);
    }

    void bind_dynamic_ubos(const DirtyUboSlice& vs_ubo, const DirtyUboSlice& ps_ubo) noexcept override {
        /* Enforce 64-byte minUniformBufferOffsetAlignment for Adreno 840 DIRTY_UBO=1 */
        if ((vs_ubo.dynamic_offset & 63u) != 0u || (ps_ubo.dynamic_offset & 63u) != 0u) {
            return;
        }
        last_vs_ubo_ = vs_ubo;
        last_ps_ubo_ = ps_ubo;
    }

    void bind_textures(uint32_t first_slot, const TextureHandle* tex, uint32_t count) noexcept override {
        if (!tex || count == 0u) return;
        if (dw8_vk_is_active()) {
            for (uint32_t i = 0; i < count; ++i) {
                (void)dw8_vk_set_texture(first_slot + i, tex[i].id);
            }
        }
    }

    void set_viewport_and_scissor(float x, float y, float w, float h,
                                  float min_z, float max_z,
                                  int32_t sc_x, int32_t sc_y, uint32_t sc_w, uint32_t sc_h) noexcept override {
        if (!dw8_vk_is_active()) return;
        const uint32_t vx = (x > 0.0f) ? static_cast<uint32_t>(x) : 0u;
        const uint32_t vy = (y > 0.0f) ? static_cast<uint32_t>(y) : 0u;
        const uint32_t vw = (w > 1.0f) ? static_cast<uint32_t>(w) : 1u;
        const uint32_t vh = (std::fabs(h) > 1.0f) ? static_cast<uint32_t>(std::fabs(h)) : 1u;
        (void)dw8_vk_set_viewport(vx, vy, vw, vh, min_z, max_z);
        (void)dw8_vk_set_scissor(1, sc_x, sc_y,
                                 sc_x + static_cast<int32_t>(sc_w),
                                 sc_y + static_cast<int32_t>(sc_h));
    }

    void draw_indexed(BufferHandle ib, BufferHandle vb, uint32_t index_count,
                      uint32_t first_index, int32_t vertex_offset) noexcept override {
        if (!in_pass_ || index_count < 3u) return;
        if (dw8_vk_is_active()) {
            if (ib.id != 0u) (void)dw8_vk_set_indices(ib.id);
            if (vb.id != 0u) (void)dw8_vk_set_stream_source(0u, vb.id, 0u, 0u);
            (void)dw8_vk_draw_indexed_primitive(kD3DPTTriangleList, vertex_offset,
                                                0u, index_count, first_index, index_count / 3u);
        }
    }

    bool is_in_pass() const noexcept { return in_pass_; }

private:
    VkAdrenoRenderDevice& owner_;
    bool                  in_pass_ = false;
    bool                  tile_heap_bound_ = false;
    uint32_t              frame_index_ = 0;
    PipelineHandle        bound_pso_{};
    RenderPassDesc        active_pass_{};
    DirtyUboSlice         last_vs_ubo_{};
    DirtyUboSlice         last_ps_ubo_{};
    alignas(16) uint8_t   push_constants_64b_[kPushConstantBytes]{};
};

class VkAdrenoRenderDevice final : public RenderDevice {
public:
    VkAdrenoRenderDevice() noexcept : cmd_(*this) {}

    bool sync_surface_and_swapchain_locked(void* native_window, uint32_t width,
                                           uint32_t height, uint64_t surface_gen) noexcept override {
        if (width == 0u || height == 0u) return false;
        if (!dw8_vk_is_active()) {
            dw8_vk_notify_surface_changed(native_window, width, height, surface_gen);
            return true;
        }
        return dw8_vk_hot_recover_swapchain(native_window, width, height, surface_gen) == 0;
    }

    ShaderHandle register_base_spirv(const uint32_t* words, size_t word_count,
                                     uint64_t bytecode_hash64) noexcept override {
        if (!words || word_count < 5u || words[0] != 0x07230203u) {
            return ShaderHandle{0u};
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (bytecode_hash64 != 0ULL) {
            auto it = hash_to_shader_.find(bytecode_hash64);
            if (it != hash_to_shader_.end()) {
                return ShaderHandle{it->second};
            }
        }
        const uint32_t id = next_shader_id_++;
        RegisteredSpirv mod;
        mod.hash64 = bytecode_hash64;
        mod.words.assign(words, words + word_count);
        shaders_.emplace(id, std::move(mod));
        if (bytecode_hash64 != 0ULL) {
            hash_to_shader_.emplace(bytecode_hash64, id);
        }
        g_diag.base_spirv_modules.store(shaders_.size(), std::memory_order_relaxed);
        return ShaderHandle{id};
    }

    PipelineHandle get_or_compile_pipeline(const GraphicsPipelineKey& key) noexcept override {
        if (key.vs.id == 0u && key.ps.id == 0u) {
            return PipelineHandle{0u};
        }
        const uint64_t kh = hash_pipeline_key(key);
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = key_to_pso_.find(kh);
        if (it != key_to_pso_.end()) {
            return PipelineHandle{it->second};
        }
        if (key.vs.id != 0u && shaders_.find(key.vs.id) == shaders_.end()) {
            return PipelineHandle{0u};
        }
        if (key.ps.id != 0u && shaders_.find(key.ps.id) == shaders_.end()) {
            return PipelineHandle{0u};
        }
        const uint32_t pid = next_pso_id_++;
        RegisteredPso rec;
        rec.vs = key.vs;
        rec.ps = key.ps;
        rec.depth_format = key.depth_format;
        rec.color_count = key.color_count;
        if (key.spec_entries && key.spec_count > 0u) {
            rec.specs.assign(key.spec_entries, key.spec_entries + key.spec_count);
        }
        psos_.emplace(pid, std::move(rec));
        key_to_pso_.emplace(kh, pid);
        g_diag.pipelines_registered.store(psos_.size(), std::memory_order_relaxed);
        return PipelineHandle{pid};
    }

    RenderCommandList* begin_frame(uint32_t frame_index) noexcept override {
        cmd_.reset_for_frame(frame_index);
        if (dw8_vk_is_active()) {
            (void)dw8_vk_begin_scene();
        }
        return &cmd_;
    }

    bool end_frame_and_present(uint32_t frame_index) noexcept override {
        if (cmd_.is_in_pass()) {
            cmd_.end_pass();
        }
        if (!dw8_vk_is_active()) {
            return true;
        }
        (void)dw8_vk_end_scene();
        return dw8_vk_present_frame(0u, 0u, frame_index) == 0;
    }

    bool lookup_pso(PipelineHandle pso, ShaderHandle* out_vs, ShaderHandle* out_ps) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = psos_.find(pso.id);
        if (it == psos_.end()) return false;
        if (out_vs) *out_vs = it->second.vs;
        if (out_ps) *out_ps = it->second.ps;
        return true;
    }

private:
    std::mutex                               mtx_;
    uint32_t                                 next_shader_id_ = 1u;
    uint32_t                                 next_pso_id_    = 1u;
    std::unordered_map<uint32_t, RegisteredSpirv> shaders_;
    std::unordered_map<uint64_t, uint32_t>        hash_to_shader_;
    std::unordered_map<uint32_t, RegisteredPso>   psos_;
    std::unordered_map<uint64_t, uint32_t>        key_to_pso_;
    VkAdrenoRenderCommandList                cmd_;
};

void VkAdrenoRenderCommandList::bind_pipeline(PipelineHandle pso) noexcept {
    bound_pso_ = pso;
    ShaderHandle vs{}, ps{};
    if (owner_.lookup_pso(pso, &vs, &ps) && dw8_vk_is_active()) {
        if (vs.id != 0u) (void)dw8_vk_set_shader(vs.id, 0);
        if (ps.id != 0u) (void)dw8_vk_set_shader(ps.id, 1);
    }
}

} // namespace

RenderDevice* get_vk_adreno_render_device() noexcept {
    static VkAdrenoRenderDevice s_device;
    return &s_device;
}

void get_vk_adreno_rhi_diagnostics(VkAdrenoRhiDiagnostics* out) noexcept {
    if (!out) return;
    out->passes_begun               = g_diag.passes_begun.load(std::memory_order_relaxed);
    out->lrz_fast_clear_passes      = g_diag.lrz_fast_clear_passes.load(std::memory_order_relaxed);
    out->transient_dont_care_stores = g_diag.transient_dont_care_stores.load(std::memory_order_relaxed);
    out->tile_bind_in_pass_rejected = g_diag.tile_bind_in_pass_rejected.load(std::memory_order_relaxed);
    out->push_constant_updates      = g_diag.push_constant_updates.load(std::memory_order_relaxed);
    out->pipelines_registered       = g_diag.pipelines_registered.load(std::memory_order_relaxed);
    out->base_spirv_modules         = g_diag.base_spirv_modules.load(std::memory_order_relaxed);
    out->last_push_constant_bytes   = g_diag.last_push_constant_bytes.load(std::memory_order_relaxed);
    out->stage1_tile_heap_locked_off = true;
}

void reset_vk_adreno_rhi_diagnostics() noexcept {
    g_diag.passes_begun.store(0u, std::memory_order_relaxed);
    g_diag.lrz_fast_clear_passes.store(0u, std::memory_order_relaxed);
    g_diag.transient_dont_care_stores.store(0u, std::memory_order_relaxed);
    g_diag.tile_bind_in_pass_rejected.store(0u, std::memory_order_relaxed);
    g_diag.push_constant_updates.store(0u, std::memory_order_relaxed);
    g_diag.last_push_constant_bytes.store(0u, std::memory_order_relaxed);
}

} // namespace aot::rhi

extern "C" int dw8_w32_rhi_self_check(void) {
    using namespace aot::rhi;
    reset_vk_adreno_rhi_diagnostics();
    RenderDevice* dev = get_vk_adreno_render_device();
    if (!dev) return -1;

    static const uint32_t kMinSpv[5] = {0x07230203u, 0x00010500u, 0u, 1u, 0u};
    ShaderHandle vs = dev->register_base_spirv(kMinSpv, 5u, 0x1111222233334444ULL);
    ShaderHandle ps = dev->register_base_spirv(kMinSpv, 5u, 0x5555666677778888ULL);
    if (vs.id == 0u || ps.id == 0u) return -2;

    SpecConstantEntry spec{0u, 0u};
    GraphicsPipelineKey key{};
    key.vs = vs;
    key.ps = ps;
    key.spec_entries = &spec;
    key.spec_count = 1u;
    key.color_formats[0] = Format::BGRA8_SRGB;
    key.color_count = 1u;
    key.depth_format = Format::D32_FLOAT;
    PipelineHandle pso = dev->get_or_compile_pipeline(key);
    PipelineHandle pso_hit = dev->get_or_compile_pipeline(key);
    if (pso.id == 0u || pso.id != pso_hit.id) return -3;

    RenderCommandList* cmd = dev->begin_frame(0u);
    if (!cmd) return -4;
    cmd->bind_tile_memory_heap(false);

    RenderPassDesc pass{};
    pass.color_count = 1u;
    pass.colors[0].load_op = LoadAction::Clear;
    pass.colors[0].store_op = StoreAction::Store;
    pass.has_depth = true;
    pass.depth.depth_load_op = LoadAction::Clear;
    pass.depth.depth_store_op = StoreAction::DontCare;
    pass.depth.clear_depth = 1.0f;
    cmd->begin_pass(pass);

    /* Calling bind_tile_memory_heap inside active pass MUST be rejected */
    cmd->bind_tile_memory_heap(true);
    cmd->bind_pipeline(pso);

    uint8_t pc64[kPushConstantBytes]{};
    cmd->set_push_constants(pc64, kPushConstantBytes);
    cmd->end_pass();
    if (!dev->end_frame_and_present(0u)) return -5;

    VkAdrenoRhiDiagnostics diag{};
    get_vk_adreno_rhi_diagnostics(&diag);
    if (diag.passes_begun != 1u ||
        diag.lrz_fast_clear_passes != 1u ||
        diag.transient_dont_care_stores != 1u ||
        diag.tile_bind_in_pass_rejected != 1u ||
        diag.last_push_constant_bytes != 64u ||
        !diag.stage1_tile_heap_locked_off) {
        return -6;
    }
    return 0;
}
