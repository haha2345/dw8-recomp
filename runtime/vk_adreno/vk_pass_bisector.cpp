/*
 * runtime/vk_adreno/vk_pass_bisector.cpp
 *
 * Stage 2a: Single-frame per-pass RT bisector (PASS[00..K]) with built-in
 * SM3.0 + SPIR-V 1.5 disassembly mapper.
 *
 * Activated strictly via:
 *   DW8_VK_BISECT_FRAME=<1-indexed frame>
 *   DW8_VK_BISECT_OUT=<output directory>
 *   DW8_VK_BISECT_FULLRES=1  (optional: write full-res previews instead of <=1520x952)
 *
 * Zero overhead when DW8_VK_BISECT_FRAME is unset or 0.
 * Zero VUID violations: Depth RT (D24_UNORM_S8_UINT / D32_SFLOAT) is ALWAYS read back
 * via a depth-copy render pass into a reusable VK_FORMAT_R32_SFLOAT color image
 * (never calling vkCmdCopyImageToBuffer directly on combined depth-stencil images).
 */

#include "vk_pass_bisector.h"
#include "sm3_ir.h"
#include "sm3_spv_emit.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define BISECT_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "DW8Bisect", __VA_ARGS__)
#define BISECT_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "DW8Bisect", __VA_ARGS__)
#else
#define BISECT_LOGI(...) do { std::fprintf(stderr, "[DW8Bisect] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define BISECT_LOGW(...) do { std::fprintf(stderr, "[DW8Bisect][WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

extern "C" {
__attribute__((weak)) void dw8_watchdog_set_exempt(uint32_t mask, int enable);
__attribute__((weak)) void dw8_watchdog_heartbeat(int thread_slot);
}

namespace dw8::vk {
namespace {

constexpr uint32_t kMaxBisectPasses = 192u;
constexpr uint32_t kMaxDumpedShaders = 128u;
constexpr uint32_t kPreviewMaxW = 1520u;
constexpr uint32_t kPreviewMaxH = 952u;

struct RgbStats {
    bool   valid = false;
    float  r_min = 0, r_mean = 0, r_max = 0;
    float  g_min = 0, g_mean = 0, g_max = 0;
    float  b_min = 0, b_mean = 0, b_max = 0;
    float  luma_min = 0, luma_mean = 0, luma_max = 0;
    uint64_t nan_inf_count = 0;
    double black_ratio = 0.0;
    double white_clip_ratio = 0.0;
};

struct DepthStats {
    bool   valid = false;
    float  d_min = 0, d_mean = 0, d_max = 0;
    double far_clear_ratio = 0.0;
    uint64_t nan_inf_count = 0;
};

struct ShaderRef {
    bool     is_ps = false;
    uint32_t shader_id = 0;
    uint64_t hash64 = 0;
    uint32_t h32 = 0;
};

struct PassRecord {
    uint32_t idx = 0;
    uint32_t rt0_id = 0;
    uint32_t ds_id = 0;
    uint32_t rt_count = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    int      color_vk_fmt = 0;
    int      depth_vk_fmt = 0;
    bool     is_srgb_rt = false;
    bool     is_ui_pass = false;
    bool     force_clear_rt = false;
    bool     force_clear_ds = false;
    bool     explicit_color_clear = false;
    uint32_t explicit_clear_argb = 0;
    bool     explicit_depth_clear = false;
    float    explicit_clear_z = 1.0f;
    uint32_t draw_count = 0;
    std::vector<uint64_t> vs_hashes;
    std::vector<uint64_t> ps_hashes;
    std::vector<uint32_t> vs_ids;
    std::vector<uint32_t> ps_ids;
    RgbStats color_stats{};
    DepthStats depth_stats{};
    std::string color_file;
    std::string depth_file;
    std::string anomaly_reason;
};

struct BisectState {
    std::atomic<uint32_t> target_frame{0};
    bool env_checked = false;
    bool active_pass_open = false;
    bool finalized = false;
    bool fullres = false;
    std::string out_dir;

    /* Current pass live targets */
    TextureObj *cur_rt0 = nullptr;
    TextureObj *cur_ds = nullptr;
    uint32_t cur_rt_count = 0;
    uint32_t cur_rw = 0;
    uint32_t cur_rh = 0;
    PassRecord cur_rec{};
    std::vector<PassRecord> passes;

    /* Reusable staging & depth-copy resources (single allocation reused across passes) */
    VkBuffer color_stage_buf = VK_NULL_HANDLE;
    VkDeviceMemory color_stage_mem = VK_NULL_HANDLE;
    void *color_stage_ptr = nullptr;
    VkDeviceSize color_stage_cap = 0;

    VkImage depth_r32_img = VK_NULL_HANDLE;
    VkDeviceMemory depth_r32_mem = VK_NULL_HANDLE;
    VkImageView depth_r32_view = VK_NULL_HANDLE;
    uint32_t depth_r32_w = 0;
    uint32_t depth_r32_h = 0;
    VkBuffer depth_stage_buf = VK_NULL_HANDLE;
    VkDeviceMemory depth_stage_mem = VK_NULL_HANDLE;
    void *depth_stage_ptr = nullptr;
    VkDeviceSize depth_stage_cap = 0;
    VkPipeline depth_copy_pipe = VK_NULL_HANDLE;
    VkDescriptorPool depth_dpool = VK_NULL_HANDLE;
    VkDescriptorSet depth_set1 = VK_NULL_HANDLE;

    /* Shader snapshots for disassembler */
    struct SavedShader {
        bool is_ps = false;
        uint64_t hash64 = 0;
        std::vector<uint32_t> bytecode;
        std::vector<uint32_t> spv;
    };
    std::unordered_map<uint64_t, SavedShader> saved_shaders;
};

BisectState g_bs;

void ensure_dir_p(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
    }
    mkdir(path.c_str(), 0755);
}

void init_bisect_env_if_needed() {
    if (g_bs.env_checked) return;
    g_bs.env_checked = true;
    const char *fe = std::getenv("DW8_VK_BISECT_FRAME");
    if (fe && fe[0]) {
        long v = std::strtol(fe, nullptr, 10);
        if (v > 0) {
            g_bs.target_frame.store(static_cast<uint32_t>(v), std::memory_order_release);
            const char *od = std::getenv("DW8_VK_BISECT_OUT");
            g_bs.out_dir = (od && od[0]) ? std::string(od) : std::string("/sdcard/Download/dw8_pass_bisect");
            const char *fr = std::getenv("DW8_VK_BISECT_FULLRES");
            g_bs.fullres = (fr && fr[0] && std::strcmp(fr, "0") != 0);
            ensure_dir_p(g_bs.out_dir);
            ensure_dir_p(g_bs.out_dir + "/shaders");
            BISECT_LOGI("Armed for frame #%ld -> %s (fullres=%d)", v, g_bs.out_dir.c_str(), g_bs.fullres ? 1 : 0);
        }
    }
}

/* Re-check env when Android applies Intent overrides before the target frame */
void maybe_refresh_env() {
    if (g_bs.finalized) return;
    const char *fe = std::getenv("DW8_VK_BISECT_FRAME");
    if (fe && fe[0]) {
        long v = std::strtol(fe, nullptr, 10);
        if (v > 0 && static_cast<uint32_t>(v) != g_bs.target_frame.load(std::memory_order_relaxed)) {
            g_bs.env_checked = false;
            init_bisect_env_if_needed();
        }
    }
}

float fp16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t(h) & 0x8000u) << 16;
    uint32_t e = (uint32_t(h) >> 10) & 0x1Fu;
    uint32_t m = uint32_t(h) & 0x03FFu;
    uint32_t out = 0;
    if (e == 0) {
        if (m == 0) {
            out = s;
        } else {
            e = 1;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            out = s | ((e + 112u) << 23) | (m << 13);
        }
    } else if (e == 31u) {
        out = s | 0x7F800000u | (m << 13);
    } else {
        out = s | ((e + 112u) << 23) | (m << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &out, 4);
    return f;
}

uint32_t vk_fmt_texel_bytes(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_R32_SFLOAT:
            return 4u;
        case VK_FORMAT_R16_SFLOAT:
            return 2u;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return 8u;
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            return 16u;
        default:
            return 0u;
    }
}

bool decode_pixel_rgb(const uint8_t *src, VkFormat fmt, float &r, float &g, float &b) {
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            b = src[0] / 255.0f; g = src[1] / 255.0f; r = src[2] / 255.0f;
            return true;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            r = src[0] / 255.0f; g = src[1] / 255.0f; b = src[2] / 255.0f;
            return true;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
            uint32_t v = 0; std::memcpy(&v, src, 4);
            r = (v & 0x3FFu) / 1023.0f;
            g = ((v >> 10) & 0x3FFu) / 1023.0f;
            b = ((v >> 20) & 0x3FFu) / 1023.0f;
            return true;
        }
        case VK_FORMAT_R16G16B16A16_SFLOAT: {
            uint16_t h[4]; std::memcpy(h, src, 8);
            r = fp16_to_f32(h[0]); g = fp16_to_f32(h[1]); b = fp16_to_f32(h[2]);
            return true;
        }
        case VK_FORMAT_R32G32B32A32_SFLOAT: {
            float f[4]; std::memcpy(f, src, 16);
            r = f[0]; g = f[1]; b = f[2];
            return true;
        }
        case VK_FORMAT_R32_SFLOAT: {
            float f = 0.0f; std::memcpy(&f, src, 4);
            r = g = b = f;
            return true;
        }
        case VK_FORMAT_R16_SFLOAT: {
            uint16_t h = 0; std::memcpy(&h, src, 2);
            r = g = b = fp16_to_f32(h);
            return true;
        }
        default:
            return false;
    }
}

uint8_t float_to_u8(float v) {
    if (!std::isfinite(v)) return 255u;
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

bool ensure_stage_buf(AdrenoBackend &b, VkBuffer &buf, VkDeviceMemory &mem, void *&ptr,
                      VkDeviceSize &cap, VkDeviceSize need) {
    if (need <= cap && buf != VK_NULL_HANDLE && ptr != nullptr) return true;
    if (ptr && mem != VK_NULL_HANDLE) { b.vk.pfn_vkUnmapMemory(b.device, mem); ptr = nullptr; }
    if (buf != VK_NULL_HANDLE) { b.vk.pfn_vkDestroyBuffer(b.device, buf, nullptr); buf = VK_NULL_HANDLE; }
    if (mem != VK_NULL_HANDLE) { b.vk.pfn_vkFreeMemory(b.device, mem, nullptr); mem = VK_NULL_HANDLE; }
    cap = 0;

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = need;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    b.vk.pfn_vkGetBufferMemoryRequirements(b.device, buf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_memory_type_exact(
        mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        b.mem_type_wc);
    if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &mem) != VK_SUCCESS) {
        b.vk.pfn_vkDestroyBuffer(b.device, buf, nullptr);
        buf = VK_NULL_HANDLE;
        return false;
    }
    b.vk.pfn_vkBindBufferMemory(b.device, buf, mem, 0);
    if (b.vk.pfn_vkMapMemory(b.device, mem, 0, need, 0, &ptr) != VK_SUCCESS) {
        b.vk.pfn_vkDestroyBuffer(b.device, buf, nullptr);
        b.vk.pfn_vkFreeMemory(b.device, mem, nullptr);
        buf = VK_NULL_HANDLE; mem = VK_NULL_HANDLE; ptr = nullptr;
        return false;
    }
    cap = need;
    return true;
}

bool ensure_depth_copy_resources(AdrenoBackend &b, uint32_t w, uint32_t h) {
    if (g_bs.depth_r32_img == VK_NULL_HANDLE || g_bs.depth_r32_w != w || g_bs.depth_r32_h != h) {
        if (g_bs.depth_r32_view) { b.vk.pfn_vkDestroyImageView(b.device, g_bs.depth_r32_view, nullptr); g_bs.depth_r32_view = VK_NULL_HANDLE; }
        if (g_bs.depth_r32_img)  { b.vk.pfn_vkDestroyImage(b.device, g_bs.depth_r32_img, nullptr); g_bs.depth_r32_img = VK_NULL_HANDLE; }
        if (g_bs.depth_r32_mem)  { b.vk.pfn_vkFreeMemory(b.device, g_bs.depth_r32_mem, nullptr); g_bs.depth_r32_mem = VK_NULL_HANDLE; }

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R32_SFLOAT;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (b.vk.pfn_vkCreateImage(b.device, &ici, nullptr, &g_bs.depth_r32_img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetImageMemoryRequirements(b.device, g_bs.depth_r32_img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type_exact(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.mem_type_dev_local);
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &g_bs.depth_r32_mem) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyImage(b.device, g_bs.depth_r32_img, nullptr);
            g_bs.depth_r32_img = VK_NULL_HANDLE;
            return false;
        }
        b.vk.pfn_vkBindImageMemory(b.device, g_bs.depth_r32_img, g_bs.depth_r32_mem, 0);
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = g_bs.depth_r32_img;
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = VK_FORMAT_R32_SFLOAT;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (b.vk.pfn_vkCreateImageView(b.device, &iv, nullptr, &g_bs.depth_r32_view) != VK_SUCCESS) return false;
        g_bs.depth_r32_w = w;
        g_bs.depth_r32_h = h;
    }

    if (g_bs.depth_copy_pipe == VK_NULL_HANDLE) {
        PsoKey pk{};
        pk.vs_hash = 0xB15EC701ULL;
        pk.ps_hash = 0xB15EC702ULL;
        pk.color_format = VK_FORMAT_R32_SFLOAT;
        pk.rt_count = 1u;
        pk.depth_format = VK_FORMAT_UNDEFINED;
        pk.cull_mode = VK_CULL_MODE_NONE;
        pk.blend_key = 0u;
        pk.depth_stencil_key = 0u;
        std::vector<VertexAttrDesc> no_attrs;
        g_bs.depth_copy_pipe = compile_graphics_pipeline_lockfree(
            b.vk, b.device, b.pipeline_layout, b.pipeline_cache,
            pk, b.builtin_vs_quad, b.builtin_ps_copy, no_attrs);
        if (g_bs.depth_copy_pipe == VK_NULL_HANDLE) return false;
    }

    if (g_bs.depth_dpool == VK_NULL_HANDLE) {
        const uint32_t pool_sets = kMaxBisectPasses + 8u;
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pool_sets * kMaxSamplers};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = pool_sets; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
        if (b.vk.pfn_vkCreateDescriptorPool(b.device, &dpci, nullptr, &g_bs.depth_dpool) != VK_SUCCESS) return false;
    }
    return ensure_stage_buf(b, g_bs.depth_stage_buf, g_bs.depth_stage_mem, g_bs.depth_stage_ptr,
                            g_bs.depth_stage_cap, static_cast<VkDeviceSize>(w) * h * 4u);
}

void cleanup_bisect_resources(AdrenoBackend &b) {
    if (b.device == VK_NULL_HANDLE) return;
    if (g_bs.color_stage_ptr && g_bs.color_stage_mem) b.vk.pfn_vkUnmapMemory(b.device, g_bs.color_stage_mem);
    if (g_bs.color_stage_buf) b.vk.pfn_vkDestroyBuffer(b.device, g_bs.color_stage_buf, nullptr);
    if (g_bs.color_stage_mem) b.vk.pfn_vkFreeMemory(b.device, g_bs.color_stage_mem, nullptr);
    g_bs.color_stage_ptr = nullptr; g_bs.color_stage_buf = VK_NULL_HANDLE; g_bs.color_stage_mem = VK_NULL_HANDLE; g_bs.color_stage_cap = 0;

    if (g_bs.depth_stage_ptr && g_bs.depth_stage_mem) b.vk.pfn_vkUnmapMemory(b.device, g_bs.depth_stage_mem);
    if (g_bs.depth_stage_buf) b.vk.pfn_vkDestroyBuffer(b.device, g_bs.depth_stage_buf, nullptr);
    if (g_bs.depth_stage_mem) b.vk.pfn_vkFreeMemory(b.device, g_bs.depth_stage_mem, nullptr);
    g_bs.depth_stage_ptr = nullptr; g_bs.depth_stage_buf = VK_NULL_HANDLE; g_bs.depth_stage_mem = VK_NULL_HANDLE; g_bs.depth_stage_cap = 0;

    if (g_bs.depth_r32_view) b.vk.pfn_vkDestroyImageView(b.device, g_bs.depth_r32_view, nullptr);
    if (g_bs.depth_r32_img)  b.vk.pfn_vkDestroyImage(b.device, g_bs.depth_r32_img, nullptr);
    if (g_bs.depth_r32_mem)  b.vk.pfn_vkFreeMemory(b.device, g_bs.depth_r32_mem, nullptr);
    g_bs.depth_r32_view = VK_NULL_HANDLE; g_bs.depth_r32_img = VK_NULL_HANDLE; g_bs.depth_r32_mem = VK_NULL_HANDLE;
    g_bs.depth_r32_w = g_bs.depth_r32_h = 0;

    if (g_bs.depth_copy_pipe) b.vk.pfn_vkDestroyPipeline(b.device, g_bs.depth_copy_pipe, nullptr);
    if (g_bs.depth_dpool) b.vk.pfn_vkDestroyDescriptorPool(b.device, g_bs.depth_dpool, nullptr);
    g_bs.depth_copy_pipe = VK_NULL_HANDLE; g_bs.depth_dpool = VK_NULL_HANDLE; g_bs.depth_set1 = VK_NULL_HANDLE;
}

bool flush_and_roll_cmd(AdrenoBackend &b) {
    flush_enc_worker(b);
    const uint32_t slot = b.cur_frame;
    FrameSync &fs = b.frames[slot];
    b.vk.pfn_vkEndCommandBuffer(fs.cmd);

    VkSemaphoreSubmitInfo wait_si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    uint32_t wait_cnt = 0u;
    if (b.pending_dma_wait_val > 0 && b.dma_timeline_sem != VK_NULL_HANDLE) {
        wait_si.semaphore = b.dma_timeline_sem;
        wait_si.value = b.pending_dma_wait_val;
        wait_si.stageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        wait_cnt = 1u;
        b.pending_dma_wait_val = 0;
    }
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = fs.cmd;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.waitSemaphoreInfoCount = wait_cnt;
    si2.pWaitSemaphoreInfos = wait_cnt ? &wait_si : nullptr;
    si2.commandBufferInfoCount = 1u;
    si2.pCommandBufferInfos = &cbsi;

    b.vk.pfn_vkResetFences(b.device, 1, &fs.in_flight);
    VkResult sub_rc = b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1u, &si2, fs.in_flight);
    VkResult wait_rc = VK_ERROR_DEVICE_LOST;
    if (sub_rc == VK_SUCCESS) {
        wait_rc = VK_TIMEOUT;
        for (uint32_t wi = 0; wi < 10u && wait_rc == VK_TIMEOUT; ++wi) {
            wait_rc = b.vk.pfn_vkWaitForFences(b.device, 1, &fs.in_flight, VK_TRUE, 1000000000ULL);
            if (dw8_watchdog_heartbeat) dw8_watchdog_heartbeat(1);
        }
    }

    VkCommandBuffer new_cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = fs.cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;
    if (b.vk.pfn_vkAllocateCommandBuffers(b.device, &cbai, &new_cmd) == VK_SUCCESS && new_cmd != VK_NULL_HANDLE) {
        fs.retired_cmds.push_back(fs.cmd);
        fs.cmd = new_cmd;
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncBeginFramePayload bfp{slot};
            enc_push_and_wake(b, ENC_OP_BEGIN_FRAME, &bfp, sizeof(bfp));
            flush_enc_worker(b);
        } else {
            VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            b.vk.pfn_vkBeginCommandBuffer(fs.cmd, &cbbi);
        }
        b.recording_frame = 1;
    } else {
        b.recording_frame = 0;
    }
    return wait_rc == VK_SUCCESS;
}

RgbStats compute_and_write_color_ppm(const uint8_t *raw, uint32_t w, uint32_t h,
                                     VkFormat fmt, const std::string &path) {
    RgbStats st{};
    const uint32_t bpp = vk_fmt_texel_bytes(fmt);
    if (!raw || bpp == 0 || w == 0 || h == 0) return st;

    st.valid = true;
    st.r_min = st.g_min = st.b_min = st.luma_min = 1e30f;
    st.r_max = st.g_max = st.b_max = st.luma_max = -1e30f;
    double r_sum = 0, g_sum = 0, b_sum = 0, l_sum = 0;
    uint64_t finite_cnt = 0, black_cnt = 0, white_cnt = 0;
    const uint64_t total = static_cast<uint64_t>(w) * h;

    for (uint64_t i = 0; i < total; ++i) {
        float r = 0, g = 0, b = 0;
        decode_pixel_rgb(raw + i * bpp, fmt, r, g, b);
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
            st.nan_inf_count++;
            continue;
        }
        const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        st.r_min = std::min(st.r_min, r); st.r_max = std::max(st.r_max, r);
        st.g_min = std::min(st.g_min, g); st.g_max = std::max(st.g_max, g);
        st.b_min = std::min(st.b_min, b); st.b_max = std::max(st.b_max, b);
        st.luma_min = std::min(st.luma_min, luma); st.luma_max = std::max(st.luma_max, luma);
        r_sum += r; g_sum += g; b_sum += b; l_sum += luma;
        finite_cnt++;
        if (r < 0.004f && g < 0.004f && b < 0.004f) black_cnt++;
        if (r >= 0.996f && g >= 0.996f && b >= 0.996f) white_cnt++;
    }
    if (finite_cnt > 0) {
        st.r_mean = static_cast<float>(r_sum / finite_cnt);
        st.g_mean = static_cast<float>(g_sum / finite_cnt);
        st.b_mean = static_cast<float>(b_sum / finite_cnt);
        st.luma_mean = static_cast<float>(l_sum / finite_cnt);
        st.black_ratio = static_cast<double>(black_cnt) / static_cast<double>(finite_cnt);
        st.white_clip_ratio = static_cast<double>(white_cnt) / static_cast<double>(finite_cnt);
    } else {
        st.r_min = st.g_min = st.b_min = st.luma_min = 0.0f;
        st.r_max = st.g_max = st.b_max = st.luma_max = 0.0f;
    }

    uint32_t stride_xy = 1u;
    if (!g_bs.fullres && (w > kPreviewMaxW || h > kPreviewMaxH)) {
        stride_xy = 2u;
    }
    const uint32_t ow = (w + stride_xy - 1u) / stride_xy;
    const uint32_t oh = (h + stride_xy - 1u) / stride_xy;
    if (FILE *fp = std::fopen(path.c_str(), "wb")) {
        std::fprintf(fp, "P6\n%u %u\n255\n", ow, oh);
        std::vector<uint8_t> row(ow * 3u);
        for (uint32_t oy = 0; oy < oh; ++oy) {
            for (uint32_t ox = 0; ox < ow; ++ox) {
                float sr = 0, sg = 0, sb = 0;
                uint32_t n = 0;
                for (uint32_t dy = 0; dy < stride_xy && oy * stride_xy + dy < h; ++dy) {
                    for (uint32_t dx = 0; dx < stride_xy && ox * stride_xy + dx < w; ++dx) {
                        uint64_t idx = static_cast<uint64_t>(oy * stride_xy + dy) * w + (ox * stride_xy + dx);
                        float r = 0, g = 0, b = 0;
                        decode_pixel_rgb(raw + idx * bpp, fmt, r, g, b);
                        sr += r; sg += g; sb += b; n++;
                    }
                }
                row[ox * 3 + 0] = float_to_u8(sr / n);
                row[ox * 3 + 1] = float_to_u8(sg / n);
                row[ox * 3 + 2] = float_to_u8(sb / n);
            }
            std::fwrite(row.data(), 1, row.size(), fp);
        }
        std::fclose(fp);
    }
    return st;
}

DepthStats compute_and_write_depth_pgm(const float *raw, uint32_t w, uint32_t h, const std::string &path) {
    DepthStats st{};
    if (!raw || w == 0 || h == 0) return st;
    st.valid = true;
    st.d_min = 1e30f; st.d_max = -1e30f;
    double sum = 0.0;
    uint64_t finite_cnt = 0, far_cnt = 0;
    const uint64_t total = static_cast<uint64_t>(w) * h;
    for (uint64_t i = 0; i < total; ++i) {
        float d = raw[i];
        if (!std::isfinite(d)) { st.nan_inf_count++; continue; }
        st.d_min = std::min(st.d_min, d);
        st.d_max = std::max(st.d_max, d);
        sum += d;
        finite_cnt++;
        if (d >= 0.9999f) far_cnt++;
    }
    if (finite_cnt > 0) {
        st.d_mean = static_cast<float>(sum / finite_cnt);
        st.far_clear_ratio = static_cast<double>(far_cnt) / static_cast<double>(finite_cnt);
    } else {
        st.d_min = st.d_max = 0.0f;
    }

    uint32_t stride_xy = (!g_bs.fullres && (w > kPreviewMaxW || h > kPreviewMaxH)) ? 2u : 1u;
    const uint32_t ow = (w + stride_xy - 1u) / stride_xy;
    const uint32_t oh = (h + stride_xy - 1u) / stride_xy;
    if (FILE *fp = std::fopen(path.c_str(), "wb")) {
        std::fprintf(fp, "P5\n%u %u\n255\n", ow, oh);
        std::vector<uint8_t> row(ow);
        for (uint32_t oy = 0; oy < oh; ++oy) {
            for (uint32_t ox = 0; ox < ow; ++ox) {
                uint64_t idx = static_cast<uint64_t>(oy * stride_xy) * w + (ox * stride_xy);
                row[ox] = float_to_u8(raw[idx]);
            }
            std::fwrite(row.data(), 1, row.size(), fp);
        }
        std::fclose(fp);
    }
    return st;
}

std::string json_esc(const std::string &s) {
    std::string out = "\"";
    for (unsigned char ch : s) {
        switch (ch) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20u) {
                    char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
        }
    }
    out.push_back('"');
    return out;
}

const char *sm3_op_name(uint32_t op) {
    using namespace dw8::sm3;
    switch (op) {
        case OP_NOP: return "nop"; case OP_MOV: return "mov"; case OP_ADD: return "add";
        case OP_SUB: return "sub"; case OP_MAD: return "mad"; case OP_MUL: return "mul";
        case OP_RCP: return "rcp"; case OP_RSQ: return "rsq"; case OP_DP3: return "dp3";
        case OP_DP4: return "dp4"; case OP_MIN: return "min"; case OP_MAX: return "max";
        case OP_SLT: return "slt"; case OP_SGE: return "sge"; case OP_EXP: return "exp";
        case OP_LOG: return "log"; case OP_LIT: return "lit"; case OP_DST: return "dst";
        case OP_LRP: return "lrp"; case OP_FRC: return "frc"; case OP_M4x4: return "m4x4";
        case OP_M4x3: return "m4x3"; case OP_M3x4: return "m3x4"; case OP_M3x3: return "m3x3";
        case OP_M3x2: return "m3x2"; case OP_CALL: return "call"; case OP_CALLNZ: return "callnz";
        case OP_LOOP: return "loop"; case OP_RET: return "ret"; case OP_ENDLOOP: return "endloop";
        case OP_LABEL: return "label"; case OP_DCL: return "dcl"; case OP_POW: return "pow";
        case OP_CRS: return "crs"; case OP_SGN: return "sgn"; case OP_ABS: return "abs";
        case OP_NRM: return "nrm"; case OP_SINCOS: return "sincos"; case OP_REP: return "rep";
        case OP_ENDREP: return "endrep"; case OP_IF: return "if"; case OP_IFC: return "ifc";
        case OP_ELSE: return "else"; case OP_ENDIF: return "endif"; case OP_BREAK: return "break";
        case OP_BREAKC: return "breakc"; case OP_MOVA: return "mova";
        case OP_TEXKILL: return "texkill"; case OP_TEXLD: return "texld"; case OP_TEXLDL: return "texldl";
        case OP_TEXLDD: return "texldd"; case OP_CMP: return "cmp"; case OP_DP2ADD: return "dp2add";
        case OP_DSX: return "dsx"; case OP_DSY: return "dsy"; case OP_SETP: return "setp";
        case OP_BREAKP: return "breakp";
        default: return "op_unk";
    }
}

const char *sm3_reg_prefix(uint32_t rtype, bool is_ps, uint32_t major) {
    using namespace dw8::sm3;
    switch (rtype) {
        case REG_TEMP: return "r";
        case REG_INPUT: return "v";
        case REG_CONST: return "c";
        case REG_ADDR_TEX: return is_ps ? "t" : "a";
        case REG_RASTOUT: return "oPos_";
        case REG_ATTROUT: return "oD";
        case REG_OUTPUT: return (major >= 3u) ? "o" : "oT";
        case REG_CONSTINT: return "i";
        case REG_COLOROUT: return "oC";
        case REG_DEPTHOUT: return "oDepth";
        case REG_SAMPLER: return "s";
        case REG_CONSTBOOL: return "b";
        case REG_LOOP: return "aL";
        case REG_MISCTYPE: return "vMisc";
        case REG_LABEL: return "l";
        case REG_PREDICATE: return "p";
        default: return "reg";
    }
}

const char *sm3_usage_name(uint32_t usage) {
    switch (usage) {
        case 0: return "position"; case 1: return "blendweight"; case 2: return "blendindices";
        case 3: return "normal"; case 4: return "psize"; case 5: return "texcoord";
        case 6: return "tangent"; case 7: return "binormal"; case 9: return "positiont";
        case 10: return "color"; case 11: return "fog"; case 12: return "depth";
        default: return "unk";
    }
}

const char *spv_op_name(uint16_t op) {
    switch (op) {
        case 1: return "OpUndef"; case 3: return "OpSource"; case 10: return "OpExtension";
        case 11: return "OpExtInstImport"; case 12: return "OpExtInst"; case 14: return "OpMemoryModel";
        case 15: return "OpEntryPoint"; case 16: return "OpExecutionMode"; case 17: return "OpCapability";
        case 19: return "OpTypeVoid"; case 20: return "OpTypeBool"; case 21: return "OpTypeInt";
        case 22: return "OpTypeFloat"; case 23: return "OpTypeVector"; case 24: return "OpTypeMatrix";
        case 25: return "OpTypeImage"; case 26: return "OpTypeSampler"; case 27: return "OpTypeSampledImage";
        case 28: return "OpTypeArray"; case 30: return "OpTypeStruct"; case 32: return "OpTypePointer";
        case 33: return "OpTypeFunction"; case 41: return "OpConstantTrue"; case 42: return "OpConstantFalse";
        case 43: return "OpConstant"; case 44: return "OpConstantComposite"; case 54: return "OpFunction";
        case 56: return "OpFunctionEnd"; case 59: return "OpVariable"; case 61: return "OpLoad";
        case 62: return "OpStore"; case 65: return "OpAccessChain"; case 71: return "OpDecorate";
        case 72: return "OpMemberDecorate"; case 79: return "OpVectorShuffle"; case 80: return "OpCompositeConstruct";
        case 81: return "OpCompositeExtract"; case 87: return "OpImageSampleImplicitLod";
        case 88: return "OpImageSampleExplicitLod"; case 90: return "OpImageSampleDrefImplicitLod";
        case 91: return "OpImageSampleDrefExplicitLod"; case 129: return "OpFAdd"; case 131: return "OpFSub";
        case 133: return "OpFMul"; case 136: return "OpFDiv"; case 145: return "OpVectorTimesScalar";
        case 148: return "OpDot"; case 245: return "OpPhi"; case 247: return "OpLoopMerge";
        case 248: return "OpLabel"; case 249: return "OpBranch"; case 250: return "OpBranchConditional";
        case 252: return "OpKill"; case 253: return "OpReturn"; case 4416: return "OpDemoteToHelperInvocation";
        default: return nullptr;
    }
}

const char *spv_dec_name(uint32_t d) {
    switch (d) {
        case 0: return "RelaxedPrecision"; case 11: return "BuiltIn"; case 30: return "Location";
        case 33: return "Binding"; case 34: return "DescriptorSet"; case 35: return "Offset";
        case 6: return "ArrayStride"; case 2: return "Block"; default: return nullptr;
    }
}

}  // namespace

std::string bisect_disassemble_sm3(const uint32_t *bytecode, uint32_t count, int is_ps) {
    std::ostringstream os;
    if (!bytecode || count == 0) { os << "; empty SM3 bytecode\n"; return os.str(); }
    dw8::sm3::ParsedShader ps{};
    std::string err;
    if (!dw8::sm3::parse_bytecode(bytecode, count, is_ps, ps, err)) {
        os << "; SM3 parse failed: " << err << "\n";
        return os.str();
    }
    os << (is_ps ? "ps_" : "vs_") << ps.major << "_" << ps.minor
       << "  ; dwords=" << count << " inputs=0x" << std::hex << ps.input_mask
       << " outputs=0x" << ps.output_mask << " samplers=0x" << ps.sampler_mask
       << " max_const=" << std::dec << ps.max_const_reg << "\n";
    for (const auto &kv : ps.def_floats) {
        float f[4]; std::memcpy(f, kv.second.bits, 16);
        os << "def c" << kv.first << ", " << f[0] << ", " << f[1] << ", " << f[2] << ", " << f[3] << "\n";
    }
    for (uint32_t i = 0; i < 16; ++i) {
        if (ps.in_decls[i].declared) {
            os << "dcl_" << sm3_usage_name(ps.in_decls[i].usage) << ps.in_decls[i].uindex << " v" << i << "\n";
        }
    }
    for (uint32_t i = 0; i < 16; ++i) {
        if (ps.out_decls[i].declared) {
            os << "dcl_" << sm3_usage_name(ps.out_decls[i].usage) << ps.out_decls[i].uindex << " o" << i << "\n";
        }
    }
    for (uint32_t i = 0; i < 16; ++i) {
        if (ps.samplers[i].declared) os << "dcl_sampler s" << i << " (type=" << ps.samplers[i].stype << ")\n";
    }
    for (const auto &ins : ps.insns) {
        if (ins.op == dw8::sm3::OP_DCL) continue;
        os << sm3_op_name(ins.op);
        if (ins.op != dw8::sm3::OP_NOP && ins.op != dw8::sm3::OP_RET && ins.op != dw8::sm3::OP_ENDIF &&
            ins.op != dw8::sm3::OP_ELSE && !ins.ops.empty()) {
            os << " ";
            for (size_t oi = 0; oi < ins.ops.size(); ++oi) {
                const auto &op = ins.ops[oi];
                if (oi > 0) os << ", ";
                os << sm3_reg_prefix(op.rtype, is_ps != 0, ps.major);
                if (op.rtype != dw8::sm3::REG_DEPTHOUT) os << op.rnum;
                if (oi == 0) {
                    uint32_t wm = (op.token >> 16) & 0xFu;
                    if (wm != 0xFu && wm != 0u) {
                        os << ".";
                        if (wm & 1u) os << "x";
                        if (wm & 2u) os << "y";
                        if (wm & 4u) os << "z";
                        if (wm & 8u) os << "w";
                    }
                } else {
                    uint32_t sw = (op.token >> 16) & 0xFFu;
                    if (sw != 0xE4u) {
                        static const char kC[4] = {'x', 'y', 'z', 'w'};
                        os << "." << kC[sw & 3] << kC[(sw >> 2) & 3] << kC[(sw >> 4) & 3] << kC[(sw >> 6) & 3];
                    }
                }
            }
        }
        os << "\n";
    }
    return os.str();
}

std::string bisect_disassemble_spv(const uint32_t *words, uint32_t word_count) {
    std::ostringstream os;
    if (!words || word_count < 5 || words[0] != 0x07230203u) {
        os << "; invalid SPIR-V header\n";
        return os.str();
    }
    os << "; SPIR-V\n; Version: " << ((words[1] >> 16) & 0xFFu) << "." << ((words[1] >> 8) & 0xFFu)
       << "\n; Bound: " << words[3] << "\n; Words: " << word_count << "\n";
    uint32_t i = 5;
    uint32_t f16_types = 0, relaxed = 0;
    while (i < word_count) {
        uint16_t wc = static_cast<uint16_t>(words[i] >> 16);
        uint16_t op = static_cast<uint16_t>(words[i] & 0xFFFFu);
        if (wc == 0 || i + wc > word_count) break;
        const char *name = spv_op_name(op);
        if (op == 22 && wc >= 3 && words[i + 2] == 16u) f16_types++;
        if ((op == 71 && wc >= 3 && words[i + 2] == 0u) || (op == 72 && wc >= 4 && words[i + 3] == 0u)) relaxed++;

        if (name) os << name;
        else os << "Op_" << op;
        if (op == 71 && wc >= 3) {
            const char *dn = spv_dec_name(words[i + 2]);
            os << " %" << words[i + 1] << " " << (dn ? dn : std::to_string(words[i + 2]));
            for (uint16_t k = 3; k < wc; ++k) os << " " << words[i + k];
        } else if (op == 72 && wc >= 4) {
            const char *dn = spv_dec_name(words[i + 3]);
            os << " %" << words[i + 1] << " " << words[i + 2] << " " << (dn ? dn : std::to_string(words[i + 3]));
            for (uint16_t k = 4; k < wc; ++k) os << " " << words[i + k];
        } else if (op == 22 && wc >= 3) {
            os << " %" << words[i + 1] << " width=" << words[i + 2];
        } else {
            for (uint16_t k = 1; k < wc && k < 8; ++k) os << " " << words[i + k];
            if (wc > 8) os << " ...";
        }
        os << "\n";
        i += wc;
    }
    os << "; Summary: OpTypeFloat16=" << f16_types << " RelaxedPrecision=" << relaxed << "\n";
    return os.str();
}

bool bisect_is_target_frame(const AdrenoBackend &b) {
    maybe_refresh_env();
    if (!g_bs.env_checked) init_bisect_env_if_needed();
    const uint32_t tf = g_bs.target_frame.load(std::memory_order_acquire);
    return (tf > 0u) && !g_bs.finalized && ((b.monotonic_frame_counter + 1u) == tf);
}

void bisect_on_pass_begin(AdrenoBackend &b, TextureObj *rt0, TextureObj *ds, uint32_t rt_count,
                          uint32_t rw, uint32_t rh, bool is_srgb_rt,
                          bool force_clear_rt, bool force_clear_ds) {
    if (g_bs.passes.size() >= kMaxBisectPasses) return;
    g_bs.active_pass_open = true;
    g_bs.cur_rt0 = rt0;
    g_bs.cur_ds = ds;
    g_bs.cur_rt_count = rt_count;
    g_bs.cur_rw = rw;
    g_bs.cur_rh = rh;
    PassRecord rec{};
    rec.idx = static_cast<uint32_t>(g_bs.passes.size());
    rec.rt0_id = b.bound_rt[0];
    rec.ds_id = b.bound_ds;
    rec.rt_count = rt_count;
    rec.w = rw;
    rec.h = rh;
    rec.color_vk_fmt = rt0 ? static_cast<int>(rt0->vk_fmt) : 0;
    rec.depth_vk_fmt = ds ? static_cast<int>(ds->vk_fmt) : 0;
    rec.is_srgb_rt = is_srgb_rt;
    rec.is_ui_pass = (rhi_cbs().is_ui_pass() != 0);
    rec.force_clear_rt = force_clear_rt;
    rec.force_clear_ds = force_clear_ds;
    g_bs.cur_rec = std::move(rec);
}

void bisect_on_clear(AdrenoBackend & /*b*/, uint32_t flags, uint32_t color_argb, float z) {
    if (!g_bs.active_pass_open) return;
    if (flags & 1u) {
        g_bs.cur_rec.explicit_color_clear = true;
        g_bs.cur_rec.explicit_clear_argb = color_argb;
    }
    if (flags & 2u) {
        g_bs.cur_rec.explicit_depth_clear = true;
        g_bs.cur_rec.explicit_clear_z = z;
    }
}

void bisect_on_draw(AdrenoBackend &b, uint32_t vs_id, uint32_t ps_id, uint32_t /*vs_h32*/, uint32_t /*ps_h32*/) {
    if (!g_bs.active_pass_open) return;
    g_bs.cur_rec.draw_count++;
    auto save_shader = [&](uint32_t sid, bool is_ps) {
        if (sid == 0u) return;
        auto it = b.shaders.find(sid);
        if (it == b.shaders.end()) return;
        const uint64_t h = it->second.hash64;
        auto &hvec = is_ps ? g_bs.cur_rec.ps_hashes : g_bs.cur_rec.vs_hashes;
        auto &ivec = is_ps ? g_bs.cur_rec.ps_ids : g_bs.cur_rec.vs_ids;
        if (std::find(hvec.begin(), hvec.end(), h) == hvec.end()) {
            hvec.push_back(h);
            ivec.push_back(sid);
        }
        if (g_bs.saved_shaders.size() < kMaxDumpedShaders &&
            g_bs.saved_shaders.find(h) == g_bs.saved_shaders.end()) {
            BisectState::SavedShader ss{};
            ss.is_ps = is_ps;
            ss.hash64 = h;
            ss.bytecode = it->second.bytecode;
            ss.spv = it->second.spv_words;
            g_bs.saved_shaders.emplace(h, std::move(ss));
        }
    };
    save_shader(vs_id, false);
    save_shader(ps_id, true);
}

void bisect_on_pass_end(AdrenoBackend &b) {
    if (!g_bs.active_pass_open) return;
    g_bs.active_pass_open = false;

    if (dw8_watchdog_set_exempt) dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 1);

    PassRecord rec = std::move(g_bs.cur_rec);
    char fname[128];
    VkCommandBuffer cmd = b.frames[b.cur_frame].cmd;
    bool did_copy_color = false;
    bool did_copy_depth = false;

    /* 1. Color RT0 copy (transition -> TRANSFER_SRC -> CopyImageToBuffer -> restore COLOR_ATTACHMENT_OPTIMAL) */
    if (g_bs.cur_rt0 && g_bs.cur_rt0->image != VK_NULL_HANDLE &&
        vk_fmt_texel_bytes(g_bs.cur_rt0->vk_fmt) > 0 && rec.w > 0 && rec.h > 0) {
        const VkDeviceSize need = static_cast<VkDeviceSize>(rec.w) * rec.h * vk_fmt_texel_bytes(g_bs.cur_rt0->vk_fmt);
        if (ensure_stage_buf(b, g_bs.color_stage_buf, g_bs.color_stage_mem, g_bs.color_stage_ptr, g_bs.color_stage_cap, need)) {
            flush_enc_worker(b);
            transition_image_barrier(b, cmd, g_bs.cur_rt0->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     g_bs.cur_rt0->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {rec.w, rec.h, 1};
            b.vk.pfn_vkCmdCopyImageToBuffer(cmd, g_bs.cur_rt0->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            g_bs.color_stage_buf, 1, &bic);
            transition_image_barrier(b, cmd, g_bs.cur_rt0->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            g_bs.cur_rt0->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            did_copy_color = true;
        }
    }

    /* 2. Depth RT copy via R32_SFLOAT render pass (100% VVL-clean for D24S8 & D32F!) */
    if (g_bs.cur_ds && g_bs.cur_ds->image != VK_NULL_HANDLE &&
        g_bs.cur_ds->sample_view != VK_NULL_HANDLE && rec.w > 0 && rec.h > 0) {
        if (ensure_depth_copy_resources(b, rec.w, rec.h)) {
            VkDescriptorSet pass_depth_set1 = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsai.descriptorPool = g_bs.depth_dpool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &b.set1_samp_layout;
            if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, &pass_depth_set1) != VK_SUCCESS ||
                pass_depth_set1 == VK_NULL_HANDLE) {
                goto skip_depth_copy;
            }
            flush_enc_worker(b);
            VkDescriptorImageInfo diis[kMaxSamplers]{};
            diis[0] = {b.default_sampler, g_bs.cur_ds->sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            for (uint32_t si = 1u; si < kMaxSamplers; ++si) {
                diis[si] = {b.default_sampler, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wds.dstSet = pass_depth_set1; wds.dstBinding = 0; wds.descriptorCount = kMaxSamplers;
            wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wds.pImageInfo = diis;
            b.vk.pfn_vkUpdateDescriptorSets(b.device, 1, &wds, 0, nullptr);

            const VkImageAspectFlags dasp = vk_depth_aspect_for_format(g_bs.cur_ds->vk_fmt);
            transition_image_barrier(b, cmd, g_bs.cur_ds->image, dasp,
                                     g_bs.cur_ds->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
            transition_image_barrier(b, cmd, g_bs.depth_r32_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = g_bs.depth_r32_view;
            ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {rec.w, rec.h}}; ri.layerCount = 1;
            ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
            b.vk.pfn_vkCmdBeginRendering(cmd, &ri);
            VkViewport vp{0.0f, 0.0f, static_cast<float>(rec.w), static_cast<float>(rec.h), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {rec.w, rec.h}};
            b.vk.pfn_vkCmdSetViewport(cmd, 0, 1, &vp);
            b.vk.pfn_vkCmdSetScissor(cmd, 0, 1, &sc);
            if (b.vk.pfn_vkCmdSetDepthBias) b.vk.pfn_vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
            if (b.vk.pfn_vkCmdSetStencilReference) b.vk.pfn_vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
            if (b.vk.pfn_vkCmdSetBlendConstants) {
                const float zblend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                b.vk.pfn_vkCmdSetBlendConstants(cmd, zblend);
            }
            if (b.vk.pfn_vkCmdSetStencilCompareMask) b.vk.pfn_vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFFFFFFFu);
            if (b.vk.pfn_vkCmdSetStencilWriteMask) b.vk.pfn_vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFFFFFFFu);
            b.vk.pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_bs.depth_copy_pipe);
            dw8_vk_push_constants_t pc{};
            b.vk.pfn_vkCmdPushConstants(cmd, b.pipeline_layout,
                                        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                        0, sizeof(pc), &pc);
            b.vk.pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b.pipeline_layout,
                                             1, 1, &pass_depth_set1, 0, nullptr);
            b.vk.pfn_vkCmdDraw(cmd, 3, 1, 0, 0);
            b.vk.pfn_vkCmdEndRendering(cmd);

            transition_image_barrier(b, cmd, g_bs.depth_r32_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy dbic{};
            dbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            dbic.imageExtent = {rec.w, rec.h, 1};
            b.vk.pfn_vkCmdCopyImageToBuffer(cmd, g_bs.depth_r32_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            g_bs.depth_stage_buf, 1, &dbic);
            transition_image_barrier(b, cmd, g_bs.cur_ds->image, dasp,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            g_bs.cur_ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            did_copy_depth = true;
        }
    skip_depth_copy:;
    }

    if ((did_copy_color || did_copy_depth) && flush_and_roll_cmd(b)) {
        if (did_copy_color) {
            std::snprintf(fname, sizeof(fname), "pass_%02u_color.ppm", rec.idx);
            rec.color_file = fname;
            rec.color_stats = compute_and_write_color_ppm(
                static_cast<const uint8_t *>(g_bs.color_stage_ptr),
                rec.w, rec.h, static_cast<VkFormat>(rec.color_vk_fmt),
                g_bs.out_dir + "/" + rec.color_file);
        }
        if (did_copy_depth) {
            std::snprintf(fname, sizeof(fname), "pass_%02u_depth.pgm", rec.idx);
            rec.depth_file = fname;
            rec.depth_stats = compute_and_write_depth_pgm(
                static_cast<const float *>(g_bs.depth_stage_ptr),
                rec.w, rec.h, g_bs.out_dir + "/" + rec.depth_file);
        }
    }

    g_bs.passes.push_back(std::move(rec));
    g_bs.cur_rt0 = nullptr;
    g_bs.cur_ds = nullptr;
}

void bisect_on_present_finalize(AdrenoBackend &b, uint32_t frame_num, TextureObj *final_img) {
    if (g_bs.finalized) return;
    const uint32_t tf = g_bs.target_frame.load(std::memory_order_acquire);
    if (tf == 0u || frame_num != tf) return;
    g_bs.finalized = true;

    if (dw8_watchdog_set_exempt) dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 1);

    /* Capture final resolved/presented image */
    RgbStats final_stats{};
    std::string final_file;
    if (final_img && final_img->image != VK_NULL_HANDLE &&
        final_img->layout != VK_IMAGE_LAYOUT_UNDEFINED &&
        vk_fmt_texel_bytes(final_img->vk_fmt) > 0) {
        const VkDeviceSize need = static_cast<VkDeviceSize>(final_img->width) * final_img->height *
                                  vk_fmt_texel_bytes(final_img->vk_fmt);
        if (ensure_stage_buf(b, g_bs.color_stage_buf, g_bs.color_stage_mem, g_bs.color_stage_ptr,
                             g_bs.color_stage_cap, need)) {
            VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
            flush_enc_worker(b);
            transition_image_barrier(b, cmd, final_img->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     final_img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {final_img->width, final_img->height, 1};
            b.vk.pfn_vkCmdCopyImageToBuffer(cmd, final_img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            g_bs.color_stage_buf, 1, &bic);
            final_img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            if (flush_and_roll_cmd(b)) {
                final_file = "final_present_color.ppm";
                final_stats = compute_and_write_color_ppm(
                    static_cast<const uint8_t *>(g_bs.color_stage_ptr),
                    final_img->width, final_img->height, final_img->vk_fmt,
                    g_bs.out_dir + "/" + final_file);
            }
        }
    }

    /* Anomaly detection & max_delta_luma tracking across per-RT pass chains */
    int first_anom_idx = -1;
    std::string first_anom_reason;
    int max_delta_idx = -1;
    float max_delta_val = -1.0f;
    std::unordered_map<uint32_t, RgbStats> prev_by_rt;

    for (auto &pr : g_bs.passes) {
        if (!pr.color_stats.valid) continue;
        const auto pit = prev_by_rt.find(pr.rt0_id);
        const bool has_prev = (pit != prev_by_rt.end());
        const float prev_luma = has_prev ? pit->second.luma_mean : 0.0f;
        const double prev_wc = has_prev ? pit->second.white_clip_ratio : 0.0;
        const float dluma = std::fabs(pr.color_stats.luma_mean - prev_luma);
        if (dluma > max_delta_val) { max_delta_val = dluma; max_delta_idx = static_cast<int>(pr.idx); }

        if (pr.color_stats.nan_inf_count > 0 || pr.depth_stats.nan_inf_count > 0) {
            pr.anomaly_reason = "NAN_OR_INF";
        } else if (has_prev && prev_luma >= 0.02f && pr.color_stats.luma_mean < 0.002f &&
                   !(pr.explicit_color_clear && (pr.explicit_clear_argb & 0x00FFFFFFu) == 0u)) {
            pr.anomaly_reason = "BLACKOUT_COLLAPSE";
        } else if (pr.color_stats.r_max > 64.0f || pr.color_stats.g_max > 64.0f || pr.color_stats.b_max > 64.0f ||
                   (has_prev && (pr.color_stats.white_clip_ratio - prev_wc) > 0.50)) {
            pr.anomaly_reason = "WHITEOUT_BLOWOUT";
        }
        if (first_anom_idx < 0 && !pr.anomaly_reason.empty()) {
            first_anom_idx = static_cast<int>(pr.idx);
            first_anom_reason = pr.anomaly_reason;
        }
        prev_by_rt[pr.rt0_id] = pr.color_stats;
    }

    /* Emit SM3 + SPIR-V disassembly files for all captured unique shaders */
    ensure_dir_p(g_bs.out_dir + "/shaders");
    for (const auto &kv : g_bs.saved_shaders) {
        const auto &ss = kv.second;
        char base[96];
        std::snprintf(base, sizeof(base), "shaders/%s_%016llx",
                      ss.is_ps ? "ps" : "vs",
                      static_cast<unsigned long long>(ss.hash64));
        const std::string full_base = g_bs.out_dir + "/" + base;
        if (!ss.bytecode.empty()) {
            std::string sm3_txt = bisect_disassemble_sm3(
                ss.bytecode.data(), static_cast<uint32_t>(ss.bytecode.size()), ss.is_ps ? 1 : 0);
            if (FILE *fp = std::fopen((full_base + ".sm3.txt").c_str(), "wb")) {
                std::fwrite(sm3_txt.data(), 1, sm3_txt.size(), fp);
                std::fclose(fp);
            }
        }
        if (!ss.spv.empty()) {
            if (FILE *fp = std::fopen((full_base + ".spv").c_str(), "wb")) {
                std::fwrite(ss.spv.data(), sizeof(uint32_t), ss.spv.size(), fp);
                std::fclose(fp);
            }
            std::string spv_asm = bisect_disassemble_spv(
                ss.spv.data(), static_cast<uint32_t>(ss.spv.size()));
            if (FILE *fp = std::fopen((full_base + ".spvasm").c_str(), "wb")) {
                std::fwrite(spv_asm.data(), 1, spv_asm.size(), fp);
                std::fclose(fp);
            }
        }
    }

    /* Write bisect_report.json */
    std::ostringstream js;
    js << "{\n";
    js << "  \"schema\": 1,\n";
    js << "  \"frame\": " << frame_num << ",\n";
    js << "  \"pass_count\": " << g_bs.passes.size() << ",\n";
    js << "  \"vuid_errors\": " << b.vuid_errors.load(std::memory_order_relaxed) << ",\n";
    if (first_anom_idx >= 0) {
        js << "  \"first_anomaly_pass\": " << first_anom_idx << ",\n";
        js << "  \"first_anomaly_reason\": " << json_esc(first_anom_reason) << ",\n";
    } else {
        js << "  \"first_anomaly_pass\": null,\n";
        js << "  \"first_anomaly_reason\": null,\n";
    }
    js << "  \"max_delta_luma_pass\": " << max_delta_idx << ",\n";
    js << "  \"max_delta_luma\": " << (max_delta_val >= 0.0f ? max_delta_val : 0.0f) << ",\n";
    js << "  \"final_present\": {\n";
    js << "    \"file\": " << json_esc(final_file) << ",\n";
    js << "    \"rgb_min\": [" << final_stats.r_min << ", " << final_stats.g_min << ", " << final_stats.b_min << "],\n";
    js << "    \"rgb_mean\": [" << final_stats.r_mean << ", " << final_stats.g_mean << ", " << final_stats.b_mean << "],\n";
    js << "    \"rgb_max\": [" << final_stats.r_max << ", " << final_stats.g_max << ", " << final_stats.b_max << "],\n";
    js << "    \"luma_mean\": " << final_stats.luma_mean << "\n";
    js << "  },\n";
    js << "  \"passes\": [\n";
    for (size_t i = 0; i < g_bs.passes.size(); ++i) {
        const auto &p = g_bs.passes[i];
        js << "    {\n";
        js << "      \"pass_idx\": " << p.idx << ",\n";
        js << "      \"rt0_id\": " << p.rt0_id << ", \"ds_id\": " << p.ds_id
           << ", \"rt_count\": " << p.rt_count << ", \"size\": [" << p.w << ", " << p.h << "],\n";
        js << "      \"color_vk_fmt\": " << p.color_vk_fmt << ", \"depth_vk_fmt\": " << p.depth_vk_fmt
           << ", \"is_srgb_rt\": " << (p.is_srgb_rt ? "true" : "false")
           << ", \"is_ui_pass\": " << (p.is_ui_pass ? "true" : "false") << ",\n";
        js << "      \"draws\": " << p.draw_count
           << ", \"explicit_color_clear\": " << (p.explicit_color_clear ? "true" : "false")
           << ", \"explicit_depth_clear\": " << (p.explicit_depth_clear ? "true" : "false") << ",\n";
        js << "      \"color_file\": " << json_esc(p.color_file)
           << ", \"depth_file\": " << json_esc(p.depth_file) << ",\n";
        js << "      \"color_stats\": {\n";
        js << "        \"valid\": " << (p.color_stats.valid ? "true" : "false")
           << ", \"rgb_min\": [" << p.color_stats.r_min << ", " << p.color_stats.g_min << ", " << p.color_stats.b_min << "]"
           << ", \"rgb_mean\": [" << p.color_stats.r_mean << ", " << p.color_stats.g_mean << ", " << p.color_stats.b_mean << "]"
           << ", \"rgb_max\": [" << p.color_stats.r_max << ", " << p.color_stats.g_max << ", " << p.color_stats.b_max << "]"
           << ", \"luma_mean\": " << p.color_stats.luma_mean
           << ", \"nan_inf_count\": " << p.color_stats.nan_inf_count
           << ", \"black_ratio\": " << p.color_stats.black_ratio
           << ", \"white_clip_ratio\": " << p.color_stats.white_clip_ratio << "\n      },\n";
        js << "      \"depth_stats\": {\n";
        js << "        \"valid\": " << (p.depth_stats.valid ? "true" : "false")
           << ", \"min\": " << p.depth_stats.d_min << ", \"mean\": " << p.depth_stats.d_mean
           << ", \"max\": " << p.depth_stats.d_max << ", \"far_clear_ratio\": " << p.depth_stats.far_clear_ratio
           << ", \"nan_inf_count\": " << p.depth_stats.nan_inf_count << "\n      },\n";
        js << "      \"anomaly_reason\": " << (p.anomaly_reason.empty() ? "null" : json_esc(p.anomaly_reason)) << ",\n";
        js << "      \"vs_hashes\": [";
        for (size_t k = 0; k < p.vs_hashes.size(); ++k) {
            char hb[32]; std::snprintf(hb, sizeof(hb), "\"%016llx\"", static_cast<unsigned long long>(p.vs_hashes[k]));
            js << (k ? ", " : "") << hb;
        }
        js << "],\n      \"ps_hashes\": [";
        for (size_t k = 0; k < p.ps_hashes.size(); ++k) {
            char hb[32]; std::snprintf(hb, sizeof(hb), "\"%016llx\"", static_cast<unsigned long long>(p.ps_hashes[k]));
            js << (k ? ", " : "") << hb;
        }
        js << "]\n    }" << (i + 1 < g_bs.passes.size() ? ",\n" : "\n");
    }
    js << "  ],\n";
    js << "  \"shaders\": [\n";
    size_t si = 0;
    for (const auto &kv : g_bs.saved_shaders) {
        const auto &ss = kv.second;
        char base[96];
        std::snprintf(base, sizeof(base), "shaders/%s_%016llx",
                      ss.is_ps ? "ps" : "vs",
                      static_cast<unsigned long long>(ss.hash64));
        js << "    { \"stage\": " << json_esc(ss.is_ps ? "ps" : "vs")
           << ", \"hash64\": " << json_esc(std::string(base).substr(11))
           << ", \"sm3\": " << json_esc(std::string(base) + ".sm3.txt")
           << ", \"spv\": " << json_esc(std::string(base) + ".spv")
           << ", \"spvasm\": " << json_esc(std::string(base) + ".spvasm") << " }"
           << (++si < g_bs.saved_shaders.size() ? ",\n" : "\n");
    }
    js << "  ]\n}\n";

    const std::string report_path = g_bs.out_dir + "/bisect_report.json";
    if (FILE *fp = std::fopen(report_path.c_str(), "wb")) {
        const std::string txt = js.str();
        std::fwrite(txt.data(), 1, txt.size(), fp);
        std::fclose(fp);
    }
    BISECT_LOGI("Frame #%u exported %zu pass(es), %zu shader(s), first_anomaly=%d (%s), max_delta=%d -> %s",
                frame_num, g_bs.passes.size(), g_bs.saved_shaders.size(),
                first_anom_idx, first_anom_idx >= 0 ? first_anom_reason.c_str() : "none",
                max_delta_idx, report_path.c_str());

    cleanup_bisect_resources(b);
    if (dw8_watchdog_set_exempt) dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 0);
}

}  // namespace dw8::vk
