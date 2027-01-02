/*
 * runtime/w32_modern/rhi/aot_thin_rhi.hpp
 *
 * Minimalist (<300 lines) plume-inspired explicit-TBDR Render Hardware Interface
 * for mobile Adreno 840 Vulkan 1.4 (and optional desktop host validation).
 *
 * Enforces explicit LoadAction / StoreAction on every render pass from Day 1,
 * specialization-constant pass-through for re-spirv, 64-byte Push Constants
 * aligned with sm3_spv_emit.h, and dirty dynamic-UBO ranges for Adreno
 * Constant RAM preamble prefetch. Zero game or CPU header dependencies.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace aot::rhi {

inline constexpr uint32_t kPushConstantBytes = 64u;

enum class Format : uint8_t {
    Unknown = 0,
    BGRA8_UNORM,
    BGRA8_SRGB,
    RGBA8_UNORM,
    RGBA8_SRGB,
    RGBA16_FLOAT,
    R16_FLOAT,
    R32_FLOAT,
    RGB10A2_UNORM,
    D24_UNORM_S8_UINT,
    D32_FLOAT,
    D32_FLOAT_S8_UINT,
    BC1_UNORM,
    BC1_SRGB,
    BC2_UNORM,
    BC2_SRGB,
    BC3_UNORM,
    BC3_SRGB
};

/* Explicit TBDR tile lifecycle actions (never implicit like desktop D3D9 wrappers) */
enum class LoadAction : uint8_t {
    Load = 0,      // Reload prior contents into GMEM (avoid when Clear or DontCare suffices)
    Clear = 1,     // Fast-clear on chip (depth clear MUST be 0.0f or 1.0f for Adreno LRZ fast-clear)
    DontCare = 2   // Zero DRAM read bandwidth into GMEM
};

enum class StoreAction : uint8_t {
    Store = 0,     // Resolve GMEM tile out to system RAM / swapchain
    DontCare = 1   // Keep transient attachment 100% on chip; zero DRAM writeback
};

enum class MemoryDomain : uint8_t {
    DeviceDefault = 0,
    HostUploadRing = 1,
    OnChipTileHeapQCOM = 2 // Stage 2 opt-in: Adreno 840 14.24 MiB Heap[2] (never pair with MUTABLE_FORMAT)
};

struct BufferHandle   { uint32_t id = 0; };
struct TextureHandle  { uint32_t id = 0; };
struct ShaderHandle   { uint32_t id = 0; };
struct PipelineHandle { uint32_t id = 0; };

struct SpecConstantEntry {
    uint32_t constant_id;
    uint32_t value_u32;
};

struct PassColorAttachment {
    TextureHandle texture{};
    LoadAction    load_op  = LoadAction::DontCare;
    StoreAction   store_op = StoreAction::Store;
    float         clear_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
};

struct PassDepthAttachment {
    TextureHandle texture{};
    LoadAction    depth_load_op    = LoadAction::Clear;
    StoreAction   depth_store_op   = StoreAction::DontCare;
    LoadAction    stencil_load_op  = LoadAction::DontCare;
    StoreAction   stencil_store_op = StoreAction::DontCare;
    float         clear_depth      = 1.0f; // Must be 0.0f or 1.0f to preserve Adreno LRZ fast-clear
    uint8_t       clear_stencil    = 0u;
    bool          read_only        = false;
};

struct RenderPassDesc {
    PassColorAttachment colors[4]{};
    uint32_t            color_count = 0;
    PassDepthAttachment depth{};
    bool                has_depth = false;
    bool                is_ui_sysmem_track = false; // True -> native 3040x1904 3K UI track bypassing GMEM
};

struct DirtyUboSlice {
    BufferHandle buffer{};
    uint32_t     dynamic_offset = 0; // 64B-aligned offset for UNIFORM_BUFFER_DYNAMIC + DIRTY_UBO=1
    uint32_t     byte_size      = 0;
};

struct GraphicsPipelineKey {
    ShaderHandle             vs{};
    ShaderHandle             ps{};
    const SpecConstantEntry* spec_entries = nullptr;
    uint32_t                 spec_count   = 0;
    Format                   color_formats[4]{};
    uint32_t                 color_count  = 1;
    Format                   depth_format = Format::Unknown;
    uint32_t                 blend_state_hash = 0;
    uint32_t                 depth_stencil_hash = 0;
    uint32_t                 raster_state_hash = 0;
};

class RenderCommandList {
public:
    virtual ~RenderCommandList() = default;

    // Must be called OUTSIDE an active render pass (VUID-vkCmdBindTileMemoryQCOM-renderpass)
    virtual void bind_tile_memory_heap(bool enable_on_chip_heap) noexcept = 0;

    virtual void begin_pass(const RenderPassDesc& desc) noexcept = 0;
    virtual void end_pass() noexcept = 0;

    virtual void bind_pipeline(PipelineHandle pso) noexcept = 0;
    virtual void set_push_constants(const void* data_64b, uint32_t size_bytes) noexcept = 0;
    virtual void bind_dynamic_ubos(const DirtyUboSlice& vs_ubo, const DirtyUboSlice& ps_ubo) noexcept = 0;
    virtual void bind_textures(uint32_t first_slot, const TextureHandle* tex, uint32_t count) noexcept = 0;
    virtual void set_viewport_and_scissor(float x, float y, float w, float h,
                                          float min_z, float max_z,
                                          int32_t sc_x, int32_t sc_y, uint32_t sc_w, uint32_t sc_h) noexcept = 0;
    virtual void draw_indexed(BufferHandle ib, BufferHandle vb, uint32_t index_count,
                              uint32_t first_index, int32_t vertex_offset) noexcept = 0;
};

class RenderDevice {
public:
    virtual ~RenderDevice() = default;

    virtual bool sync_surface_and_swapchain_locked(void* native_window, uint32_t width,
                                                   uint32_t height, uint64_t surface_gen) noexcept = 0;
    virtual ShaderHandle register_base_spirv(const uint32_t* words, size_t word_count,
                                             uint64_t bytecode_hash64) noexcept = 0;
    // Thread-safe for Oryon Perf-core (0x1E) asset-streaming worker async precompilation
    virtual PipelineHandle get_or_compile_pipeline(const GraphicsPipelineKey& key) noexcept = 0;
    virtual RenderCommandList* begin_frame(uint32_t frame_index) noexcept = 0;
    virtual bool end_frame_and_present(uint32_t frame_index) noexcept = 0;
};

/* Global Adreno 840 Vulkan 1.4 RenderDevice singleton implemented in w32_modern */
RenderDevice* get_vk_adreno_render_device() noexcept;

} // namespace aot::rhi
