/*
 * tests/host_d3d9_state_test.cpp
 *
 * Phase B Milestone M2.6b (WP-B5b | P1-10/11, P2-04, NEW-B06/07, RT-06, RT-10, RT-11)
 * comprehensive quantitative verification suite under ASan + Lavapipe + Khronos VVL:
 *   1. Frozen 64B PsoKey & "D8V2" (0x32563844) prewarm binary compatibility with
 *      17-bit two-sided stencil packed in depth_stencil_key[6..22]; frozen 32B COM
 *      header; zero OpTypeFloat 16 in builtin_ps_gamma_lut SPIR-V.
 *   2. 6x hardcoded 1920x1200 fallback convergence to active presentation/backbuffer
 *      dimensions across GetAdapterDisplayMode, CreateDevice(0x0), GetDisplayMode,
 *      GetViewport, surface singletons, and Reset.
 *   3. dev_GetViewport (incl. SetRenderTarget reset), dev_GetScissorRect, and
 *      DW8_D3D9_KIND_IBUFFER vtable (GetType()==7, 20B GetDesc canary intact).
 *   4. ctab_SetIntArray ASan + hardware PROT_NONE guard-page test (exact 4B/20B
 *      unpadded buffers -> zero OOB reads, zero-padded tail, clamped to 16 int4 regs).
 *   5. 300-round randomized StateBlock capture/apply fuzz (ALL, PIXELSTATE,
 *      VERTEXSTATE, BeginStateBlock..EndStateBlock recording isolation, >128 live
 *      simultaneous StateBlocks + recycling) across 21 samplers (0..15, 256, 257..260),
 *      16 vertex streams + frequencies, 8 TSS stages, RS, VS/PS, VDecl<->FVF, IB,
 *      viewport, scissor, clip planes, and VS/PS f/i/b constants -> 0 mismatches.
 *   6. dev_Reset resets g_vk_live, KTGL cached constants, and Gamma ramp.
 *   7. 2P split-screen local Clear (rects[i] n viewport n scissor, scaled by DRS
 *      (sx, sy), empty-intersection no-op) -> strict left/right isolation, VUID == 0.
 *   8. Two-sided stencil (CW vs CCW) + dynamic stencil compare/write masks (RS58/59)
 *      + dynamic BLEND_CONSTANTS & blend factors 12/13/14/15 (zero PSO miss on RS193).
 *   9. Lazy Color RT Snapshot (DW8_VK_RT_SNAPSHOT=1 simultaneous RT0 + Texture(0)
 *      under DRS scaling with zero VK_EXT_attachment_feedback_loop_layout; env=0
 *      fallback to dummy_white_tex).
 *  10. Format-aware depth bias (D16 -> 2^16, D24S8 -> 2^24, D32F -> 2^23) verified
 *      numerically and on coplanar decals across D16, D24S8, and D32F_LOCKABLE.
 *  11. Post-upscale 256x3 Gamma LUT (DW8_VK_GAMMA_LUT=1 after SPATIAL_CR_CAS,
 *      zero-cost identity bypass, asymmetric R/G/B curve, env=0 bypass).
 *  12. Dual PSNR >= 35.0 dB checks:
 *      (a) Multi-feature offline synthetic scene Lavapipe vs exact CPU reference;
 *      (b) Static build/host_pc/dxvk_ref_3040x1904.ppm full present pipeline check.
 */
#include "../runtime/d3d9_bridge/d3d9_ctab.h"
#include "../runtime/d3d9_bridge/d3d9_fmt_table.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/vk_adreno/vk_adreno_backend.h"
#include "../runtime/vk_adreno/vk_adreno_internal.h"
#include "../runtime/ktgl_hook/ktgl_hook.h"
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/win32/win32_common.h"
#include "../tools/shader_lift/sm3_spv_emit.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

static_assert(sizeof(dw8::vk::PsoKey) == 64, "M2.6b REDLINE: sizeof(PsoKey) MUST remain frozen at 64 bytes");
static_assert(dw8::vk::kPrewarmMagicDw8Vk == 0x32563844u, "M2.6b REDLINE: prewarm magic MUST stay frozen at D8V2");

extern "C" {
const dw8_func_entry_t g_dw8_lifted_funcs[] = {{0u, nullptr}};
const uint32_t         g_dw8_lifted_count   = 0u;

void     dw8_register_d3d9_shims(void);
void     dw8_d3d9_shutdown(void);
uint32_t dw8_d3d9_get_glyph_tagged_count(void);
void     dw8_d3d9_test_glyph_tag_clear_all(void);
}

#define CHECK_M26B(cond, msg)                                                      \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[M2.6b FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            return 1;                                                              \
        }                                                                          \
    } while (0)

namespace {

constexpr uint32_t d3d_op(uint16_t op, uint8_t len) {
    return (static_cast<uint32_t>(len) << 24) | static_cast<uint32_t>(op);
}
constexpr uint32_t d3d_dst(uint8_t type, uint16_t num, uint8_t wmask = 0xFu) {
    uint32_t hi = (static_cast<uint32_t>(type) >> 3) & 0x3u;
    uint32_t lo = static_cast<uint32_t>(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) |
           (static_cast<uint32_t>(wmask) << 16) | (static_cast<uint32_t>(num) & 0x7FFu);
}
constexpr uint32_t d3d_src(uint8_t type, uint16_t num, uint32_t swz = 0xE4u) {
    uint32_t hi = (static_cast<uint32_t>(type) >> 3) & 0x3u;
    uint32_t lo = static_cast<uint32_t>(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) |
           ((swz & 0xFFu) << 16) | (static_cast<uint32_t>(num) & 0x7FFu);
}
constexpr uint32_t d3d_dcl_usage(uint8_t usage, uint8_t idx, uint8_t tex_type = 0) {
    return 0x80000000u | (static_cast<uint32_t>(usage) & 0xFu) |
           ((static_cast<uint32_t>(idx) & 0xFu) << 16) |
           ((static_cast<uint32_t>(tex_type) & 0xFu) << 27);
}
uint32_t f2u(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}
float u2f(uint32_t u) {
    float v = 0.0f;
    std::memcpy(&v, &u, 4);
    return v;
}

uint32_t call_vtbl(CPU *cpu, uint32_t obj_va, uint32_t slot, std::initializer_list<uint32_t> args) {
    std::vector<uint32_t> av(args);
    for (auto it = av.rbegin(); it != av.rend(); ++it) {
        push32(cpu, *it);
    }
    push32(cpu, obj_va);
    push32(cpu, 0x00401900u);
    uint32_t fn = rd32(rd32(obj_va) + slot * 4u);
    dispatch(cpu, fn);
    return cpu->eax;
}

double compute_rgb_psnr(const uint8_t *rgba_a, const uint8_t *rgba_b, size_t px_count, int b_stride = 4) {
    if (px_count == 0) return 0.0;
    double sse = 0.0;
    for (size_t i = 0; i < px_count; ++i) {
        for (int c = 0; c < 3; ++c) {
            double d = static_cast<double>(rgba_a[i * 4 + c]) - static_cast<double>(rgba_b[i * b_stride + c]);
            sse += d * d;
        }
    }
    double mse = sse / (static_cast<double>(px_count) * 3.0);
    if (mse <= 1e-12) return 99.0;
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

bool readback_tex_obj_rgba8(dw8::vk::TextureObj &rt, std::vector<uint8_t> &out_rgba) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    end_rendering_if_active(b);
    flush_enc_worker(b);
    if (b.recording_frame) {
        b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
        VkCommandBufferSubmitInfo cbsi{};
        cbsi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cbsi.commandBuffer = b.frames[b.cur_frame].cmd;
        VkSubmitInfo2 si2{};
        si2.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si2.commandBufferInfoCount = 1;
        si2.pCommandBufferInfos = &cbsi;
        b.vk.pfn_vkResetFences(b.device, 1, &b.frames[b.cur_frame].in_flight);
        b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1, &si2, b.frames[b.cur_frame].in_flight);
        b.vk.pfn_vkWaitForFences(b.device, 1, &b.frames[b.cur_frame].in_flight, VK_TRUE, 5000000000ULL);
        b.recording_frame = 0;
    }
    b.vk.pfn_vkDeviceWaitIdle(b.device);

    if (rt.image == VK_NULL_HANDLE || rt.width == 0u || rt.height == 0u) return false;
    const uint32_t w = rt.width;
    const uint32_t h = rt.height;
    const VkDeviceSize sz = static_cast<VkDeviceSize>(w) * h * 4u;

    VkBuffer rbuf = VK_NULL_HANDLE;
    VkDeviceMemory rmem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = sz;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &rbuf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    b.vk.pfn_vkGetBufferMemoryRequirements(b.device, rbuf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_memory_type_exact(
        mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
    if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &rmem) != VK_SUCCESS) {
        b.vk.pfn_vkDestroyBuffer(b.device, rbuf, nullptr);
        return false;
    }
    b.vk.pfn_vkBindBufferMemory(b.device, rbuf, rmem, 0);

    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);

    const VkImageLayout orig_layout =
        (rt.layout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_IMAGE_LAYOUT_GENERAL : rt.layout;
    VkImageMemoryBarrier2 b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b0.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b0.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b0.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b0.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b0.oldLayout = rt.layout;
    b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b0.image = rt.image;
    b0.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di0{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di0.imageMemoryBarrierCount = 1;
    di0.pImageMemoryBarriers = &b0;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di0);

    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageExtent = {w, h, 1};
    b.vk.pfn_vkCmdCopyImageToBuffer(b.xfer_cmd, rt.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);

    VkImageLayout restore_layout = (orig_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
                                       ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageMemoryBarrier2 b1 = b0;
    b1.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b1.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b1.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b1.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.newLayout = restore_layout;
    VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di1.imageMemoryBarrierCount = 1;
    di1.pImageMemoryBarriers = &b1;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di1);
    rt.layout = restore_layout;

    b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);
    VkCommandBufferSubmitInfo xcbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    xcbsi.commandBuffer = b.xfer_cmd;
    VkSubmitInfo2 xsi2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    xsi2.commandBufferInfoCount = 1;
    xsi2.pCommandBufferInfos = &xcbsi;
    b.vk.pfn_vkQueueSubmit2(b.xfer_queue, 1, &xsi2, VK_NULL_HANDLE);
    b.vk.pfn_vkQueueWaitIdle(b.xfer_queue);

    void *ptr = nullptr;
    out_rgba.resize(static_cast<size_t>(sz));
    if (b.vk.pfn_vkMapMemory(b.device, rmem, 0, sz, 0, &ptr) == VK_SUCCESS && ptr) {
        std::memcpy(out_rgba.data(), ptr, static_cast<size_t>(sz));
        b.vk.pfn_vkUnmapMemory(b.device, rmem);
    }
    b.vk.pfn_vkDestroyBuffer(b.device, rbuf, nullptr);
    b.vk.pfn_vkFreeMemory(b.device, rmem, nullptr);

    const bool is_bgra = (rt.vk_fmt == VK_FORMAT_B8G8R8A8_UNORM || rt.vk_fmt == VK_FORMAT_B8G8R8A8_SRGB);
    if (is_bgra) {
        const size_t px = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < px; ++i) {
            std::swap(out_rgba[i * 4 + 0], out_rgba[i * 4 + 2]);
        }
    }
    return true;
}

bool readback_rt_id_rgba8(uint32_t rt_id, std::vector<uint8_t> &out_rgba) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    auto it = b.textures.find(rt_id);
    if (it == b.textures.end()) return false;
    return readback_tex_obj_rgba8(it->second, out_rgba);
}

bool load_ppm_p6(const char *path, uint32_t &out_w, uint32_t &out_h, std::vector<uint8_t> &out_rgb) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    char magic[16] = {};
    if (std::fscanf(f, "%15s", magic) != 1 || std::strcmp(magic, "P6") != 0) {
        std::fclose(f);
        return false;
    }
    auto skip_ws_comments = [&]() {
        int ch = 0;
        while ((ch = std::fgetc(f)) != EOF) {
            if (ch == '#') {
                while ((ch = std::fgetc(f)) != EOF && ch != '\n') {}
            } else if (ch > ' ') {
                std::ungetc(ch, f);
                break;
            }
        }
    };
    unsigned w = 0, h = 0, maxv = 0;
    skip_ws_comments();
    if (std::fscanf(f, "%u", &w) != 1) { std::fclose(f); return false; }
    skip_ws_comments();
    if (std::fscanf(f, "%u", &h) != 1) { std::fclose(f); return false; }
    skip_ws_comments();
    if (std::fscanf(f, "%u", &maxv) != 1 || maxv != 255u || w == 0u || h == 0u) {
        std::fclose(f);
        return false;
    }
    (void)std::fgetc(f); /* single whitespace byte after maxval */
    const size_t nbytes = static_cast<size_t>(w) * h * 3u;
    out_rgb.resize(nbytes);
    const size_t got = std::fread(out_rgb.data(), 1, nbytes, f);
    std::fclose(f);
    if (got != nbytes) return false;
    out_w = w;
    out_h = h;
    return true;
}

/* Build a minimal valid VS 3.0 shader embedding a CTAB block with two INT4 uniforms:
 *   [0] "g_ivec1"     : RegisterSet=INT4(1), RegisterIndex=3,  RegisterCount=4 (int4[4])
 *   [1] "g_ivec_edge" : RegisterSet=INT4(1), RegisterIndex=14, RegisterCount=8 (clamps to 2 regs) */
std::vector<uint32_t> build_vs_with_int4_ctab() {
    std::vector<uint8_t> ctab;
    auto push_u16 = [&](uint16_t v) {
        ctab.push_back(static_cast<uint8_t>(v & 0xFFu));
        ctab.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto push_u32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) ctab.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto push_str = [&](const char *s) -> uint32_t {
        uint32_t off = static_cast<uint32_t>(ctab.size());
        size_t n = std::strlen(s) + 1u;
        ctab.insert(ctab.end(), reinterpret_cast<const uint8_t *>(s), reinterpret_cast<const uint8_t *>(s) + n);
        while (ctab.size() & 3u) ctab.push_back(0u);
        return off;
    };

    /* Reserve 28B D3DXSHADER_CONSTANTTABLE + 2*20B D3DXSHADER_CONSTANTINFO = 68B */
    ctab.resize(28u + 40u, 0u);
    const uint32_t creator_off = push_str("dw8-m26b-test");
    const uint32_t target_off  = push_str("vs_3_0");
    const uint32_t name0_off   = push_str("g_ivec1");
    const uint32_t name1_off   = push_str("g_ivec_edge");

    const uint32_t type0_off = static_cast<uint32_t>(ctab.size());
    push_u16(1u /* VECTOR */); push_u16(2u /* INT */);
    push_u16(1u /* rows */);   push_u16(4u /* cols */);
    push_u16(4u /* elems */);  push_u16(0u);
    push_u32(0u);

    const uint32_t type1_off = static_cast<uint32_t>(ctab.size());
    push_u16(1u /* VECTOR */); push_u16(2u /* INT */);
    push_u16(1u /* rows */);   push_u16(4u /* cols */);
    push_u16(8u /* elems */);  push_u16(0u);
    push_u32(0u);

    auto wr_le32 = [&](uint32_t off, uint32_t v) {
        for (int i = 0; i < 4; ++i) ctab[off + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    auto wr_le16 = [&](uint32_t off, uint16_t v) {
        ctab[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        ctab[off + 1] = static_cast<uint8_t>(v >> 8);
    };
    /* Header */
    wr_le32(0u,  28u);
    wr_le32(4u,  creator_off);
    wr_le32(8u,  0xFFFE0300u);
    wr_le32(12u, 2u);   /* Constants = 2 */
    wr_le32(16u, 28u);  /* ConstantInfo offset */
    wr_le32(20u, 0u);
    wr_le32(24u, target_off);

    /* ConstantInfo[0]: g_ivec1 @ i3..i6 */
    wr_le32(28u + 0u,  name0_off);
    wr_le16(28u + 4u,  1u /* INT4 */);
    wr_le16(28u + 6u,  3u /* reg_index */);
    wr_le16(28u + 8u,  4u /* reg_count */);
    wr_le16(28u + 10u, 0u);
    wr_le32(28u + 12u, type0_off);
    wr_le32(28u + 16u, 0u);

    /* ConstantInfo[1]: g_ivec_edge @ i14, count 8 -> clamped to 2 */
    wr_le32(48u + 0u,  name1_off);
    wr_le16(48u + 4u,  1u /* INT4 */);
    wr_le16(48u + 6u,  14u /* reg_index */);
    wr_le16(48u + 8u,  8u  /* reg_count */);
    wr_le16(48u + 10u, 0u);
    wr_le32(48u + 12u, type1_off);
    wr_le32(48u + 16u, 0u);

    while (ctab.size() & 3u) ctab.push_back(0u);
    const uint32_t ctab_dwords = static_cast<uint32_t>(ctab.size() / 4u);
    const uint32_t comment_dwords = 1u + ctab_dwords; /* 'CTAB' + payload */

    std::vector<uint32_t> bc;
    bc.push_back(0xFFFE0300u);
    bc.push_back((comment_dwords << 16) | 0xFFFEu);
    bc.push_back(0x42415443u); /* 'CTAB' */
    for (uint32_t i = 0; i < ctab_dwords; ++i) {
        uint32_t w = 0u;
        std::memcpy(&w, ctab.data() + i * 4u, 4u);
        bc.push_back(w);
    }
    bc.push_back(d3d_op(0x001F, 2)); bc.push_back(d3d_dcl_usage(0, 0)); bc.push_back(d3d_dst(1, 0));
    bc.push_back(d3d_op(0x001F, 2)); bc.push_back(d3d_dcl_usage(0, 0)); bc.push_back(d3d_dst(6, 0));
    bc.push_back(d3d_op(0x0001, 2)); bc.push_back(d3d_dst(6, 0));       bc.push_back(d3d_src(1, 0));
    bc.push_back(0x0000FFFFu);
    return bc;
}

struct PosColUvVert {
    float x, y, z, w;
    float u, v;
};

} /* namespace */

int main(int argc, char **argv) {
    const char *json_out = nullptr;
    const char *ref_ppm_override = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json-out") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        } else if (std::strcmp(argv[i], "--dxvk-ref") == 0 && i + 1 < argc) {
            ref_ppm_override = argv[++i];
        }
    }

    std::printf("=== M2.6b (WP-B5b): D3D9 StateBlock/Gamma/Reset, 2P Clear, Two-Sided Stencil & RT Snapshot Test ===\n");

    setenv("DW8_VK_VALIDATION", "1", 1);
    setenv("DW8_VK_GAMMA_LUT", "1", 1);
    setenv("DW8_VK_RT_SNAPSHOT", "1", 1);

    CHECK_M26B(dw8_mem_init() == 0, "dw8_mem_init");
    CHECK_M26B(mprotect(DW8_PTR(0x00400000u), 0x00A00000u, PROT_READ | PROT_WRITE) == 0,
               "map synthetic PE image window for ktgl_hook scan");
    CHECK_M26B(dw8_dispatch_init() == 0, "dw8_dispatch_init");
    dw8_register_d3d9_shims();

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = dw8_tib_alloc(1002u, stack_top, stack_bottom);
    CPU cpu{};
    cpu.esp = stack_top;
    cpu.fs_base = tib_va;
    const uint32_t esp0 = cpu.esp;

    uint32_t fn_d3dcreate = dw8_lookup_proc_address("d3d9.dll", "Direct3DCreate9");
    uint32_t fn_get_ctab  = dw8_lookup_proc_address("d3dx9_43.dll", "D3DXGetShaderConstantTable");
    CHECK_M26B(fn_d3dcreate != 0u && fn_get_ctab != 0u, "lookup Direct3DCreate9 & D3DXGetShaderConstantTable");

    push32(&cpu, 32u);
    push32(&cpu, 0x00401800u);
    dispatch(&cpu, fn_d3dcreate);
    const uint32_t d3d9_va = cpu.eax;
    CHECK_M26B(d3d9_va >= DW8_COM_ARENA_BASE && cpu.esp == esp0, "Direct3DCreate9 succeeded");
    CHECK_M26B(dw8_vk_is_active() == 1, "vk_adreno backend active on Lavapipe");

    dw8::vk::AdrenoBackend &b = dw8::vk::backend();

    /* ========================================================================
     * 1. 6x Hardcoded 1920x1200 Fallback Convergence (GAP-P1-10, RT-11)
     * ======================================================================== */
    uint32_t mode_va = dw8_heap_alloc(32u, 1);
    uint32_t pp_va   = dw8_heap_alloc(64u, 1);
    uint32_t vp_va   = dw8_heap_alloc(32u, 1);
    uint32_t rect_va = dw8_heap_alloc(16u, 1);
    uint32_t out_va  = dw8_heap_alloc(16u, 1);
    uint32_t desc_va = dw8_heap_alloc(48u, 1);

    uint32_t hr = call_vtbl(&cpu, d3d9_va, 8u /* GetAdapterDisplayMode */, {0u, mode_va});
    CHECK_M26B(hr == DW8_S_OK && rd32(mode_va + 0u) == 3040u && rd32(mode_va + 4u) == 1904u,
               "GetAdapterDisplayMode converges to active 3040x1904 (never hardcoded 1920x1200)");

    /* CreateDevice with BackBufferWidth=0, BackBufferHeight=0 -> must adopt 3040x1904 */
    std::memset(DW8_PTR(pp_va), 0, 64u);
    wr32(pp_va + 0x08u, 21u); /* A8R8G8B8 */
    wr32(pp_va + 0x0Cu, 1u);
    wr32(pp_va + 0x20u, 1u);  /* Windowed */
    wr32(pp_va + 0x24u, 1u);  /* EnableAutoDepthStencil */
    wr32(pp_va + 0x28u, 75u); /* D24S8 */
    uint32_t dev_out_va = dw8_heap_alloc(4u, 1);
    hr = call_vtbl(&cpu, d3d9_va, 16u /* CreateDevice */,
                   {0u, 1u, 0x00200010u, 0x40u, pp_va, dev_out_va});
    const uint32_t dev_va = rd32(dev_out_va);
    CHECK_M26B(hr == DW8_S_OK && dev_va >= DW8_COM_ARENA_BASE &&
               rd32(pp_va + 0x00u) == 3040u && rd32(pp_va + 0x04u) == 1904u,
               "CreateDevice(0x0) converges to active 3040x1904");

    const uint32_t gamma_fp16_cnt = dw8_vk_spv_count_float16_types(
        b.gamma_lut_spv_words.data(), static_cast<uint32_t>(b.gamma_lut_spv_words.size()));
    CHECK_M26B(!b.gamma_lut_spv_words.empty() && b.builtin_ps_gamma_lut != VK_NULL_HANDLE && gamma_fp16_cnt == 0u,
               "builtin_ps_gamma_lut SPIR-V compiled with ZERO OpTypeFloat 16");

    hr = call_vtbl(&cpu, dev_va, 8u /* GetDisplayMode */, {0u, mode_va});
    CHECK_M26B(hr == DW8_S_OK && rd32(mode_va + 0u) == 3040u && rd32(mode_va + 4u) == 1904u,
               "dev_GetDisplayMode converges to active 3040x1904");

    hr = call_vtbl(&cpu, dev_va, 48u /* GetViewport */, {vp_va});
    CHECK_M26B(hr == DW8_S_OK && rd32(vp_va + 0u) == 0u && rd32(vp_va + 4u) == 0u &&
               rd32(vp_va + 8u) == 3040u && rd32(vp_va + 12u) == 1904u &&
               u2f(rd32(vp_va + 16u)) == 0.0f && u2f(rd32(vp_va + 20u)) == 1.0f,
               "default dev_GetViewport converges to active 3040x1904");

    wr32(out_va, 0u);
    hr = call_vtbl(&cpu, dev_va, 18u /* GetBackBuffer */, {0u, 0u, 0u, out_va});
    uint32_t bb_surf = rd32(out_va);
    CHECK_M26B(hr == DW8_S_OK && bb_surf != 0u, "GetBackBuffer(0)");
    call_vtbl(&cpu, bb_surf, 12u /* surf_GetDesc */, {desc_va});
    CHECK_M26B(rd32(desc_va + 24u) == 3040u && rd32(desc_va + 28u) == 1904u,
               "BackBuffer singleton surface GetDesc == 3040x1904");
    call_vtbl(&cpu, bb_surf, 2u /* Release */, {});

    /* Reset to 2560x1600, then Reset(0x0) -> stays 2560x1600 (never 1920x1200!), then back to 3040x1904 */
    wr32(pp_va + 0x00u, 2560u);
    wr32(pp_va + 0x04u, 1600u);
    hr = call_vtbl(&cpu, dev_va, 16u /* Reset */, {pp_va});
    CHECK_M26B(hr == DW8_S_OK, "Reset(2560x1600)");
    call_vtbl(&cpu, dev_va, 8u /* GetDisplayMode */, {0u, mode_va});
    call_vtbl(&cpu, dev_va, 48u /* GetViewport */, {vp_va});
    CHECK_M26B(rd32(mode_va + 0u) == 2560u && rd32(mode_va + 4u) == 1600u &&
               rd32(vp_va + 8u) == 2560u && rd32(vp_va + 12u) == 1600u,
               "GetDisplayMode & GetViewport track Reset(2560x1600)");
    wr32(pp_va + 0x00u, 0u);
    wr32(pp_va + 0x04u, 0u);
    hr = call_vtbl(&cpu, dev_va, 16u /* Reset(0x0) */, {pp_va});
    CHECK_M26B(hr == DW8_S_OK && rd32(pp_va + 0x00u) == 2560u && rd32(pp_va + 0x04u) == 1600u,
               "Reset(0x0) preserves active 2560x1600 backbuffer dims without 1920x1200 fallback");
    wr32(pp_va + 0x00u, 3040u);
    wr32(pp_va + 0x04u, 1904u);
    CHECK_M26B(call_vtbl(&cpu, dev_va, 16u /* Reset(3040x1904) */, {pp_va}) == DW8_S_OK,
               "Reset back to 3040x1904");

    /* ========================================================================
     * 2. GetViewport, GetScissorRect & DW8_D3D9_KIND_IBUFFER vtbl (GAP-P2-04)
     * ======================================================================== */
    wr32(vp_va + 0u, 120u);  wr32(vp_va + 4u, 80u);
    wr32(vp_va + 8u, 1400u); wr32(vp_va + 12u, 900u);
    wr32(vp_va + 16u, f2u(0.125f)); wr32(vp_va + 20u, f2u(0.875f));
    CHECK_M26B(call_vtbl(&cpu, dev_va, 47u /* SetViewport */, {vp_va}) == DW8_S_OK, "SetViewport");
    std::memset(DW8_PTR(vp_va), 0, 24u);
    CHECK_M26B(call_vtbl(&cpu, dev_va, 48u /* GetViewport */, {vp_va}) == DW8_S_OK &&
               rd32(vp_va + 0u) == 120u && rd32(vp_va + 4u) == 80u &&
               rd32(vp_va + 8u) == 1400u && rd32(vp_va + 12u) == 900u &&
               std::fabs(u2f(rd32(vp_va + 16u)) - 0.125f) < 1e-6f &&
               std::fabs(u2f(rd32(vp_va + 20u)) - 0.875f) < 1e-6f,
               "GetViewport exact round-trip");

    /* SetRenderTarget(0, offscreen_512x256) automatically resets viewport */
    wr32(out_va, 0u);
    CHECK_M26B(call_vtbl(&cpu, dev_va, 28u /* CreateRenderTarget */,
                         {512u, 256u, 21u, 0u, 0u, 0u, out_va, 0u}) == DW8_S_OK,
               "CreateRenderTarget(512x256)");
    uint32_t rt_512x256 = rd32(out_va);
    call_vtbl(&cpu, dev_va, 37u /* SetRenderTarget */, {0u, rt_512x256});
    call_vtbl(&cpu, dev_va, 48u /* GetViewport */, {vp_va});
    CHECK_M26B(rd32(vp_va + 0u) == 0u && rd32(vp_va + 4u) == 0u &&
               rd32(vp_va + 8u) == 512u && rd32(vp_va + 12u) == 256u,
               "SetRenderTarget(0, 512x256) resets live viewport to 512x256");
    wr32(out_va, 0u);
    call_vtbl(&cpu, dev_va, 18u /* GetBackBuffer */, {0u, 0u, 0u, out_va});
    bb_surf = rd32(out_va);
    call_vtbl(&cpu, dev_va, 37u /* SetRenderTarget */, {0u, bb_surf});
    call_vtbl(&cpu, bb_surf, 2u, {});
    call_vtbl(&cpu, rt_512x256, 2u, {});

    wr32(rect_va + 0u, 64u); wr32(rect_va + 4u, 32u);
    wr32(rect_va + 8u, 1280u); wr32(rect_va + 12u, 720u);
    CHECK_M26B(call_vtbl(&cpu, dev_va, 75u /* SetScissorRect */, {rect_va}) == DW8_S_OK, "SetScissorRect");
    std::memset(DW8_PTR(rect_va), 0, 16u);
    CHECK_M26B(call_vtbl(&cpu, dev_va, 76u /* GetScissorRect */, {rect_va}) == DW8_S_OK &&
               rd32(rect_va + 0u) == 64u && rd32(rect_va + 4u) == 32u &&
               rd32(rect_va + 8u) == 1280u && rd32(rect_va + 12u) == 720u,
               "GetScissorRect exact round-trip");

    /* DW8_D3D9_KIND_IBUFFER vtbl verification (fmt=101 INDEX16, fmt=102 INDEX32, fmt=0->101) */
    for (uint32_t ib_fmt : {101u, 102u, 0u}) {
        uint32_t exp_fmt = (ib_fmt == 102u) ? 102u : 101u;
        uint32_t ib_obj = dw8_d3d9_alloc_guest_obj(DW8_D3D9_KIND_IBUFFER, 2048u, 0u, ib_fmt);
        CHECK_M26B(ib_obj >= DW8_COM_ARENA_BASE, "dw8_d3d9_alloc_guest_obj(DW8_D3D9_KIND_IBUFFER)");
        uint32_t rtype = call_vtbl(&cpu, ib_obj, 10u /* GetType */, {});
        CHECK_M26B(rtype == 7u /* D3DRTYPE_INDEXBUFFER */,
                   "DW8_D3D9_KIND_IBUFFER GetType() == 7 (D3DRTYPE_INDEXBUFFER, never 6 VERTEXBUFFER)");
        std::memset(DW8_PTR(desc_va), 0, 32u);
        wr32(desc_va + 20u, 0xCAFEBABEu); /* canary immediately past 20-byte D3DINDEXBUFFER_DESC */
        CHECK_M26B(call_vtbl(&cpu, ib_obj, 13u /* ib_GetDesc */, {desc_va}) == DW8_S_OK &&
                   rd32(desc_va + 0u) == exp_fmt &&
                   rd32(desc_va + 4u) == 7u &&
                   rd32(desc_va + 16u) == 2048u &&
                   rd32(desc_va + 20u) == 0xCAFEBABEu,
                   "DW8_D3D9_KIND_IBUFFER 20-byte GetDesc exact & +20 canary intact");
        dw8_d3d9_recycle_guest_obj(ib_obj);
    }

    /* ========================================================================
     * 3. ctab_SetIntArray ASan + Hardware PROT_NONE Guard-Page Test
     * ======================================================================== */
    {
        std::vector<uint32_t> vs_ctab_bc = build_vs_with_int4_ctab();
        uint32_t bc_va = dw8_heap_alloc(static_cast<uint32_t>(vs_ctab_bc.size() * 4u), 0);
        std::memcpy(DW8_PTR(bc_va), vs_ctab_bc.data(), vs_ctab_bc.size() * 4u);
        wr32(out_va, 0u);
        push32(&cpu, out_va);
        push32(&cpu, bc_va);
        push32(&cpu, 0x00401800u);
        dispatch(&cpu, fn_get_ctab);
        uint32_t ctab_va = rd32(out_va);
        CHECK_M26B(cpu.eax == DW8_S_OK && ctab_va >= DW8_COM_ARENA_BASE && cpu.esp == esp0,
                   "D3DXGetShaderConstantTable parsed synthetic INT4 CTAB");

        uint32_t n0_va = dw8_heap_alloc(16u, 1);
        uint32_t n1_va = dw8_heap_alloc(16u, 1);
        std::strcpy(static_cast<char *>(DW8_PTR(n0_va)), "g_ivec1");
        std::strcpy(static_cast<char *>(DW8_PTR(n1_va)), "g_ivec_edge");
        uint32_t h_ivec1 = call_vtbl(&cpu, ctab_va, 9u /* GetConstantByName */, {0u, n0_va});
        uint32_t h_edge  = call_vtbl(&cpu, ctab_va, 9u /* GetConstantByName */, {0u, n1_va});
        CHECK_M26B(h_ivec1 != 0u && h_edge != 0u, "GetConstantByName resolved g_ivec1 & g_ivec_edge");

        /* Allocate 3 contiguous pages on guest heap; make the 2nd page PROT_NONE guard page! */
        const uint32_t page_sz = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
        uint32_t raw_guard = dw8_heap_alloc(page_sz * 3u, 1);
        uint32_t guard_page_va = (raw_guard + page_sz) & ~(page_sz - 1u);
        if (guard_page_va - raw_guard < 128u) guard_page_va += page_sz;
        CHECK_M26B(mprotect(DW8_PTR(guard_page_va), page_sz, PROT_NONE) == 0,
                   "arm PROT_NONE guard page immediately after ctab_SetIntArray input buffer");

        /* Also mirror through ASan-checked exact heap allocations */
        int32_t *asan_1 = new int32_t[1];
        asan_1[0] = 0x13572468;
        const int32_t seed_prev[16] = {
            99, 98, 97, 96,  95, 94, 93, 92,  91, 90, 89, 88,  87, 86, 85, 84
        };
        uint32_t i_scratch = dw8_heap_alloc(128u, 1);
        std::memcpy(DW8_PTR(i_scratch), seed_prev, sizeof(seed_prev));
        call_vtbl(&cpu, dev_va, 96u /* SetVSConstI */, {3u, i_scratch, 4u});

        /* Case A: Count = 1 (4 bytes placed at guard_page_va - 4) into int4[4] -> 1 reg updated, tail zeroed */
        uint32_t p_1int = guard_page_va - 4u;
        std::memcpy(DW8_PTR(p_1int), asan_1, 4u);
        hr = call_vtbl(&cpu, ctab_va, 16u /* SetIntArray */, {dev_va, h_ivec1, p_1int, 1u});
        delete[] asan_1;
        CHECK_M26B(hr == DW8_S_OK, "ctab_SetIntArray(Count=1) survived PROT_NONE guard page");
        std::memset(DW8_PTR(i_scratch), 0, 64u);
        call_vtbl(&cpu, dev_va, 97u /* GetVSConstI */, {3u, i_scratch, 4u});
        const auto *got1 = static_cast<const int32_t *>(DW8_PTR(i_scratch));
        CHECK_M26B(got1[0] == 0x13572468 && got1[1] == 0 && got1[2] == 0 && got1[3] == 0,
                   "ctab_SetIntArray(Count=1) zero-padded i3.yzw without reading OOB");

        /* Case B: Count = 5 (20 bytes at guard_page_va - 20) -> 2 regs updated, i4.yzw zero-padded */
        int32_t *asan_5 = new int32_t[5]{11, 22, 33, 44, 55};
        uint32_t p_5int = guard_page_va - 20u;
        std::memcpy(DW8_PTR(p_5int), asan_5, 20u);
        hr = call_vtbl(&cpu, ctab_va, 16u /* SetIntArray */, {dev_va, h_ivec1, p_5int, 5u});
        delete[] asan_5;
        CHECK_M26B(hr == DW8_S_OK, "ctab_SetIntArray(Count=5) survived PROT_NONE guard page");
        std::memset(DW8_PTR(i_scratch), 0, 64u);
        call_vtbl(&cpu, dev_va, 97u /* GetVSConstI */, {3u, i_scratch, 4u});
        CHECK_M26B(got1[0] == 11 && got1[1] == 22 && got1[2] == 33 && got1[3] == 44 &&
                   got1[4] == 55 && got1[5] == 0  && got1[6] == 0  && got1[7] == 0,
                   "ctab_SetIntArray(Count=5) zero-padded i4.yzw without reading OOB");

        /* Case C: reg_index=14, reg_count=8, Count=20 (80 bytes at guard_page_va - 80) -> clamped to 2 regs (i14..i15) */
        int32_t *asan_20 = new int32_t[20];
        for (int i = 0; i < 20; ++i) asan_20[i] = 1000 + i;
        uint32_t p_20int = guard_page_va - 80u;
        std::memcpy(DW8_PTR(p_20int), asan_20, 80u);
        hr = call_vtbl(&cpu, ctab_va, 16u /* SetIntArray */, {dev_va, h_edge, p_20int, 20u});
        delete[] asan_20;
        CHECK_M26B(hr == DW8_S_OK, "ctab_SetIntArray(reg=14,cnt=20) clamped to 16 int4 registers");
        std::memset(DW8_PTR(i_scratch), 0, 64u);
        call_vtbl(&cpu, dev_va, 97u /* GetVSConstI */, {14u, i_scratch, 2u});
        for (int i = 0; i < 8; ++i) {
            CHECK_M26B(got1[i] == 1000 + i, "ctab_SetIntArray clamped i14..i15 values exact");
        }

        CHECK_M26B(mprotect(DW8_PTR(guard_page_va), page_sz, PROT_READ | PROT_WRITE) == 0,
                   "disarm PROT_NONE guard page");
        call_vtbl(&cpu, ctab_va, 2u /* Release */, {});
    }

    /* ========================================================================
     * 4. 300-Round Randomized StateBlock Fuzz + >128 Dynamic Slot Stress
     * ======================================================================== */
    uint32_t sb_mismatches = 0u;
    constexpr uint32_t kSbRounds = 300u;
    {
        /* Create real guest textures, VBs, IBs, VDecls, VS, PS for StateBlock binding */
        std::array<uint32_t, 6> tex_pool{};
        for (size_t i = 0; i < tex_pool.size(); ++i) {
            wr32(out_va, 0u);
            CHECK_M26B(call_vtbl(&cpu, dev_va, 23u /* CreateTexture */,
                                 {16u, 16u, 1u, 0u, 21u, 1u, out_va, 0u}) == DW8_S_OK, "CreateTexture pool");
            tex_pool[i] = rd32(out_va);
        }
        std::array<uint32_t, 6> vb_pool{};
        for (size_t i = 0; i < vb_pool.size(); ++i) {
            wr32(out_va, 0u);
            CHECK_M26B(call_vtbl(&cpu, dev_va, 26u /* CreateVertexBuffer */,
                                 {256u, 0u, 0u, 0u, out_va, 0u}) == DW8_S_OK, "CreateVertexBuffer pool");
            vb_pool[i] = rd32(out_va);
        }
        std::array<uint32_t, 3> ib_pool{};
        for (size_t i = 0; i < ib_pool.size(); ++i) {
            wr32(out_va, 0u);
            uint32_t fmt = (i == 2) ? 102u : 101u;
            CHECK_M26B(call_vtbl(&cpu, dev_va, 27u /* CreateIndexBuffer */,
                                 {256u, 0u, fmt, 0u, out_va, 0u}) == DW8_S_OK, "CreateIndexBuffer pool");
            ib_pool[i] = rd32(out_va);
        }
        const uint8_t decl_a[24] = {
            0, 0, 0, 0, 3, 0, 0, 0,
            0, 0, 16, 0, 1, 0, 5, 0,
            0xFF, 0, 0, 0, 17, 0, 0, 0
        };
        const uint8_t decl_b[24] = {
            0, 0, 0, 0, 2, 0, 0, 0,
            1, 0, 0, 0, 4, 0, 10, 0,
            0xFF, 0, 0, 0, 17, 0, 0, 0
        };
        uint32_t decl_buf_va = dw8_heap_alloc(64u, 1);
        std::memcpy(DW8_PTR(decl_buf_va), decl_a, 24u);
        wr32(out_va, 0u);
        call_vtbl(&cpu, dev_va, 86u /* CreateVertexDeclaration */, {decl_buf_va, out_va});
        uint32_t vdecl_a = rd32(out_va);
        std::memcpy(DW8_PTR(decl_buf_va), decl_b, 24u);
        wr32(out_va, 0u);
        call_vtbl(&cpu, dev_va, 86u, {decl_buf_va, out_va});
        uint32_t vdecl_b = rd32(out_va);

        const uint32_t min_vs_bc[] = {
            0xFFFE0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(1, 0),
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(6, 0),
            d3d_op(0x0001, 2), d3d_dst(6, 0), d3d_src(1, 0),
            0x0000FFFFu
        };
        const uint32_t min_ps_bc[] = {
            0xFFFF0300u,
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(2, 0),
            0x0000FFFFu
        };
        uint32_t sbc_va = dw8_heap_alloc(128u, 1);
        std::memcpy(DW8_PTR(sbc_va), min_vs_bc, sizeof(min_vs_bc));
        wr32(out_va, 0u); call_vtbl(&cpu, dev_va, 91u /* CreateVertexShader */, {sbc_va, out_va});
        uint32_t vs_a = rd32(out_va);
        wr32(out_va, 0u); call_vtbl(&cpu, dev_va, 91u, {sbc_va, out_va});
        uint32_t vs_b = rd32(out_va);
        std::memcpy(DW8_PTR(sbc_va), min_ps_bc, sizeof(min_ps_bc));
        wr32(out_va, 0u); call_vtbl(&cpu, dev_va, 106u /* CreatePixelShader */, {sbc_va, out_va});
        uint32_t ps_a = rd32(out_va);
        wr32(out_va, 0u); call_vtbl(&cpu, dev_va, 106u, {sbc_va, out_va});
        uint32_t ps_b = rd32(out_va);

        /* Stress >128 simultaneous live StateBlocks (160 live blocks, zero wraparound collision) */
        std::vector<uint32_t> many_sbs(160u, 0u);
        for (uint32_t i = 0; i < 160u; ++i) {
            call_vtbl(&cpu, dev_va, 57u /* SetRenderState */, {193u /* BLENDFACTOR */, 0x11000000u + i});
            call_vtbl(&cpu, dev_va, 69u /* SetSamplerState */, {257u + (i & 3u), 5u /* MAGFILTER */, 1u + (i % 3u)});
            wr32(out_va, 0u);
            CHECK_M26B(call_vtbl(&cpu, dev_va, 59u /* CreateStateBlock */, {1u /* D3DSBT_ALL */, out_va}) == DW8_S_OK,
                       "CreateStateBlock >128 capacity");
            many_sbs[i] = rd32(out_va);
        }
        for (uint32_t i = 0; i < 160u; ++i) {
            call_vtbl(&cpu, many_sbs[i], 5u /* Apply */, {});
            call_vtbl(&cpu, dev_va, 58u /* GetRenderState */, {193u, out_va});
            uint32_t got_bf = rd32(out_va);
            call_vtbl(&cpu, dev_va, 68u /* GetSamplerState */, {257u + (i & 3u), 5u, out_va});
            uint32_t got_sf = rd32(out_va);
            if (got_bf != 0x11000000u + i || got_sf != 1u + (i % 3u)) sb_mismatches++;
        }
        for (uint32_t sb : many_sbs) call_vtbl(&cpu, sb, 2u /* Release */, {});
        CHECK_M26B(sb_mismatches == 0u, "160 simultaneous StateBlocks isolated with 0 slot wraparound collisions");

        /* Full 300-round randomized capture/clobber/apply fuzz */
        static constexpr uint32_t kStages21[21] = {
            0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
            256, 257, 258, 259, 260
        };
        static constexpr uint32_t kPixelRs[] = {
            7, 14, 15, 19, 20, 23, 24, 25, 27, 52, 53, 54, 55, 56, 57, 58, 59, 60,
            168, 171, 174, 175, 185, 186, 187, 188, 189, 190, 193, 194, 195, 206, 207, 208, 209
        };
        static constexpr uint32_t kVertexRs[] = {
            22, 137, 152, 154, 161
        };

        struct FullSnap {
            uint32_t prs[sizeof(kPixelRs) / sizeof(kPixelRs[0])];
            uint32_t vrs[sizeof(kVertexRs) / sizeof(kVertexRs[0])];
            uint32_t samp[21][4]; /* types 1(ADDRU), 2(ADDRV), 5(MAG), 11(SRGB) */
            uint32_t tex[21];
            uint32_t tss[8][3];   /* types 1(COLOROP), 2(COLORARG1), 24(TTF) */
            uint32_t vb[16];
            uint32_t vb_off[16];
            uint32_t vb_str[16];
            uint32_t freq[16];
            uint32_t ib;
            uint32_t vs;
            uint32_t ps;
            bool     use_fvf;
            uint32_t vdecl;
            uint32_t fvf;
            uint32_t vp[6];
            int32_t  sc[4];
            float    clips[6][4];
            float    vs_f[256][4];
            int32_t  vs_i[16][4];
            uint32_t vs_b[16];
            float    ps_f[224][4];
            int32_t  ps_i[16][4];
            uint32_t ps_b[16];
        };

        const uint32_t c_buf_va = dw8_heap_alloc(4096u + 512u, 1);
        std::mt19937 rng(0xD8B526B0u);

        auto gen_snap = [&](FullSnap &s) {
            for (size_t i = 0; i < sizeof(kPixelRs) / sizeof(kPixelRs[0]); ++i) s.prs[i] = rng() & 0xFFFFu;
            s.prs[0] &= 1u;  /* ZENABLE */
            s.prs[1] &= 1u;  /* ZWRITEENABLE */
            s.prs[3] = 1u + (rng() % 15u); /* SRCBLEND 1..15 */
            s.prs[4] = 1u + (rng() % 15u); /* DESTBLEND 1..15 */
            s.prs[5] = 1u + (rng() % 8u);  /* ZFUNC */
            for (size_t i = 0; i < sizeof(kVertexRs) / sizeof(kVertexRs[0]); ++i) s.vrs[i] = rng() & 0x3Fu;
            s.vrs[0] = 1u + (rng() % 3u); /* CULLMODE 1..3 */

            for (int st = 0; st < 21; ++st) {
                s.samp[st][0] = 1u + (rng() % 4u);
                s.samp[st][1] = 1u + (rng() % 4u);
                s.samp[st][2] = 1u + (rng() % 3u);
                s.samp[st][3] = rng() & 1u;
                uint32_t pick = rng() % (tex_pool.size() + 1u);
                s.tex[st] = (pick == 0u) ? 0u : tex_pool[pick - 1u];
            }
            for (int t = 0; t < 8; ++t) {
                s.tss[t][0] = 1u + (rng() % 6u);
                s.tss[t][1] = rng() & 7u;
                s.tss[t][2] = (rng() & 1u) ? 256u : 0u;
            }
            for (int st = 0; st < 16; ++st) {
                uint32_t pick = rng() % (vb_pool.size() + 1u);
                s.vb[st] = (pick == 0u) ? 0u : vb_pool[pick - 1u];
                s.vb_off[st] = s.vb[st] ? ((rng() % 8u) * 16u) : 0u;
                s.vb_str[st] = s.vb[st] ? (16u + (rng() % 4u) * 8u) : 0u;
                s.freq[st] = 1u + (rng() % 16u);
            }
            uint32_t ib_pick = rng() % (ib_pool.size() + 1u);
            s.ib = (ib_pick == 0u) ? 0u : ib_pool[ib_pick - 1u];
            uint32_t vs_pick = rng() % 3u;
            s.vs = (vs_pick == 0u) ? 0u : (vs_pick == 1u ? vs_a : vs_b);
            uint32_t ps_pick = rng() % 3u;
            s.ps = (ps_pick == 0u) ? 0u : (ps_pick == 1u ? ps_a : ps_b);
            s.use_fvf = (rng() & 1u) != 0u;
            if (s.use_fvf) {
                s.fvf = (rng() & 1u) ? 0x144u : 0x112u;
                s.vdecl = 0u;
            } else {
                s.vdecl = (rng() & 1u) ? vdecl_a : vdecl_b;
                s.fvf = 0u;
            }
            s.vp[0] = (rng() % 8u) * 16u;
            s.vp[1] = (rng() % 8u) * 16u;
            s.vp[2] = 640u + (rng() % 1200u);
            s.vp[3] = 360u + (rng() % 900u);
            s.vp[4] = f2u(0.05f * static_cast<float>(rng() % 5u));
            s.vp[5] = f2u(0.75f + 0.05f * static_cast<float>(rng() % 5u));
            s.sc[0] = static_cast<int32_t>(rng() % 200u);
            s.sc[1] = static_cast<int32_t>(rng() % 200u);
            s.sc[2] = s.sc[0] + 400 + static_cast<int32_t>(rng() % 800u);
            s.sc[3] = s.sc[1] + 300 + static_cast<int32_t>(rng() % 600u);
            for (int ci = 0; ci < 6; ++ci) {
                for (int k = 0; k < 4; ++k) s.clips[ci][k] = static_cast<float>(static_cast<int>(rng() % 200u) - 100) * 0.125f;
            }
            for (int r = 0; r < 256; ++r) {
                for (int k = 0; k < 4; ++k) s.vs_f[r][k] = static_cast<float>((rng() % 1024u)) * 0.25f - 64.0f;
            }
            for (int r = 0; r < 224; ++r) {
                for (int k = 0; k < 4; ++k) s.ps_f[r][k] = static_cast<float>((rng() % 1024u)) * 0.25f - 64.0f;
            }
            for (int r = 0; r < 16; ++r) {
                for (int k = 0; k < 4; ++k) {
                    s.vs_i[r][k] = static_cast<int32_t>(rng() % 10000u) - 5000;
                    s.ps_i[r][k] = static_cast<int32_t>(rng() % 10000u) - 5000;
                }
                s.vs_b[r] = rng() & 1u;
                s.ps_b[r] = rng() & 1u;
            }
        };

        auto apply_snap_to_dev = [&](const FullSnap &s) {
            for (size_t i = 0; i < sizeof(kPixelRs) / sizeof(kPixelRs[0]); ++i)
                call_vtbl(&cpu, dev_va, 57u, {kPixelRs[i], s.prs[i]});
            for (size_t i = 0; i < sizeof(kVertexRs) / sizeof(kVertexRs[0]); ++i)
                call_vtbl(&cpu, dev_va, 57u, {kVertexRs[i], s.vrs[i]});
            static constexpr uint32_t kSampTypes[4] = {1u, 2u, 5u, 11u};
            for (int st = 0; st < 21; ++st) {
                for (int ti = 0; ti < 4; ++ti)
                    call_vtbl(&cpu, dev_va, 69u, {kStages21[st], kSampTypes[ti], s.samp[st][ti]});
                call_vtbl(&cpu, dev_va, 65u, {kStages21[st], s.tex[st]});
            }
            static constexpr uint32_t kTssTypes[3] = {1u, 2u, 24u};
            for (int t = 0; t < 8; ++t) {
                for (int ti = 0; ti < 3; ++ti)
                    call_vtbl(&cpu, dev_va, 67u, {static_cast<uint32_t>(t), kTssTypes[ti], s.tss[t][ti]});
            }
            for (uint32_t st = 0; st < 16u; ++st) {
                call_vtbl(&cpu, dev_va, 100u /* SetStreamSource */, {st, s.vb[st], s.vb_off[st], s.vb_str[st]});
                call_vtbl(&cpu, dev_va, 102u /* SetStreamSourceFreq */, {st, s.freq[st]});
            }
            call_vtbl(&cpu, dev_va, 104u /* SetIndices */, {s.ib});
            call_vtbl(&cpu, dev_va, 92u  /* SetVertexShader */, {s.vs});
            call_vtbl(&cpu, dev_va, 107u /* SetPixelShader */, {s.ps});
            if (s.use_fvf) {
                call_vtbl(&cpu, dev_va, 87u /* SetVertexDeclaration */, {0u});
                call_vtbl(&cpu, dev_va, 89u /* SetFVF */, {s.fvf});
            } else {
                call_vtbl(&cpu, dev_va, 89u /* SetFVF */, {0u});
                call_vtbl(&cpu, dev_va, 87u /* SetVertexDeclaration */, {s.vdecl});
            }
            for (int i = 0; i < 6; ++i) wr32(vp_va + i * 4u, s.vp[i]);
            call_vtbl(&cpu, dev_va, 47u /* SetViewport */, {vp_va});
            for (int i = 0; i < 4; ++i) wr32(rect_va + i * 4u, static_cast<uint32_t>(s.sc[i]));
            call_vtbl(&cpu, dev_va, 75u /* SetScissorRect */, {rect_va});
            for (uint32_t ci = 0; ci < 6u; ++ci) {
                std::memcpy(DW8_PTR(c_buf_va), s.clips[ci], 16u);
                call_vtbl(&cpu, dev_va, 55u /* SetClipPlane */, {ci, c_buf_va});
            }
            std::memcpy(DW8_PTR(c_buf_va), s.vs_f, sizeof(s.vs_f));
            call_vtbl(&cpu, dev_va, 94u /* SetVSConstF */, {0u, c_buf_va, 256u});
            std::memcpy(DW8_PTR(c_buf_va), s.vs_i, sizeof(s.vs_i));
            call_vtbl(&cpu, dev_va, 96u /* SetVSConstI */, {0u, c_buf_va, 16u});
            std::memcpy(DW8_PTR(c_buf_va), s.vs_b, sizeof(s.vs_b));
            call_vtbl(&cpu, dev_va, 98u /* SetVSConstB */, {0u, c_buf_va, 16u});

            std::memcpy(DW8_PTR(c_buf_va), s.ps_f, sizeof(s.ps_f));
            call_vtbl(&cpu, dev_va, 109u /* SetPSConstF */, {0u, c_buf_va, 224u});
            std::memcpy(DW8_PTR(c_buf_va), s.ps_i, sizeof(s.ps_i));
            call_vtbl(&cpu, dev_va, 111u /* SetPSConstI */, {0u, c_buf_va, 16u});
            std::memcpy(DW8_PTR(c_buf_va), s.ps_b, sizeof(s.ps_b));
            call_vtbl(&cpu, dev_va, 113u /* SetPSConstB */, {0u, c_buf_va, 16u});
        };

        auto verify_dev_matches = [&](const FullSnap &exp_pixel, const FullSnap &exp_vert,
                                      const FullSnap &exp_other) -> uint32_t {
            uint32_t mis = 0u;
            static constexpr uint32_t kSampTypes[4] = {1u, 2u, 5u, 11u};
            static constexpr uint32_t kTssTypes[3] = {1u, 2u, 24u};
            for (size_t i = 0; i < sizeof(kPixelRs) / sizeof(kPixelRs[0]); ++i) {
                call_vtbl(&cpu, dev_va, 58u, {kPixelRs[i], out_va});
                if (rd32(out_va) != exp_pixel.prs[i]) mis++;
            }
            for (size_t i = 0; i < sizeof(kVertexRs) / sizeof(kVertexRs[0]); ++i) {
                call_vtbl(&cpu, dev_va, 58u, {kVertexRs[i], out_va});
                if (rd32(out_va) != exp_vert.vrs[i]) mis++;
            }
            for (int st = 0; st < 21; ++st) {
                const FullSnap &es = (st < 16) ? exp_pixel : exp_vert;
                for (int ti = 0; ti < 4; ++ti) {
                    call_vtbl(&cpu, dev_va, 68u, {kStages21[st], kSampTypes[ti], out_va});
                    if (rd32(out_va) != es.samp[st][ti]) mis++;
                }
                call_vtbl(&cpu, dev_va, 64u /* GetTexture */, {kStages21[st], out_va});
                if (rd32(out_va) != exp_other.tex[st]) mis++;
                if (rd32(out_va)) call_vtbl(&cpu, rd32(out_va), 2u, {});
            }
            for (int t = 0; t < 8; ++t) {
                for (int ti = 0; ti < 3; ++ti) {
                    call_vtbl(&cpu, dev_va, 66u, {static_cast<uint32_t>(t), kTssTypes[ti], out_va});
                    if (rd32(out_va) != exp_pixel.tss[t][ti]) mis++;
                }
            }
            uint32_t off_out = dw8_heap_alloc(8u, 1);
            uint32_t str_out = off_out + 4u;
            for (uint32_t st = 0; st < 16u; ++st) {
                call_vtbl(&cpu, dev_va, 101u /* GetStreamSource */, {st, out_va, off_out, str_out});
                uint32_t gvb = rd32(out_va);
                if (gvb != exp_other.vb[st] || rd32(off_out) != exp_other.vb_off[st] ||
                    rd32(str_out) != exp_other.vb_str[st]) mis++;
                if (gvb) call_vtbl(&cpu, gvb, 2u, {});
                call_vtbl(&cpu, dev_va, 103u /* GetStreamSourceFreq */, {st, out_va});
                if (rd32(out_va) != exp_vert.freq[st]) mis++;
            }
            dw8_heap_free(off_out);
            call_vtbl(&cpu, dev_va, 105u /* GetIndices */, {out_va});
            if (rd32(out_va) != exp_other.ib) mis++;
            if (rd32(out_va)) call_vtbl(&cpu, rd32(out_va), 2u, {});

            call_vtbl(&cpu, dev_va, 93u /* GetVertexShader */, {out_va});
            if (rd32(out_va) != exp_vert.vs) mis++;
            if (rd32(out_va)) call_vtbl(&cpu, rd32(out_va), 2u, {});

            call_vtbl(&cpu, dev_va, 108u /* GetPixelShader */, {out_va});
            if (rd32(out_va) != exp_pixel.ps) mis++;
            if (rd32(out_va)) call_vtbl(&cpu, rd32(out_va), 2u, {});

            if (exp_vert.use_fvf) {
                call_vtbl(&cpu, dev_va, 90u /* GetFVF */, {out_va});
                if (rd32(out_va) != exp_vert.fvf || b.bound_fvf != exp_vert.fvf || b.bound_vdecl != 0u) mis++;
            } else {
                call_vtbl(&cpu, dev_va, 88u /* GetVertexDeclaration */, {out_va});
                if (rd32(out_va) != exp_vert.vdecl || b.bound_vdecl != exp_vert.vdecl) mis++;
                if (rd32(out_va)) call_vtbl(&cpu, rd32(out_va), 2u, {});
            }

            call_vtbl(&cpu, dev_va, 48u /* GetViewport */, {vp_va});
            for (int i = 0; i < 6; ++i) {
                if (rd32(vp_va + i * 4u) != exp_other.vp[i]) mis++;
            }
            call_vtbl(&cpu, dev_va, 76u /* GetScissorRect */, {rect_va});
            for (int i = 0; i < 4; ++i) {
                if (static_cast<int32_t>(rd32(rect_va + i * 4u)) != exp_other.sc[i]) mis++;
            }
            for (uint32_t ci = 0; ci < 6u; ++ci) {
                call_vtbl(&cpu, dev_va, 56u /* GetClipPlane */, {ci, c_buf_va});
                if (std::memcmp(DW8_PTR(c_buf_va), exp_other.clips[ci], 16u) != 0) mis++;
            }

            call_vtbl(&cpu, dev_va, 95u /* GetVSConstF */, {0u, c_buf_va, 256u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_vert.vs_f, sizeof(exp_vert.vs_f)) != 0) mis++;
            call_vtbl(&cpu, dev_va, 97u /* GetVSConstI */, {0u, c_buf_va, 16u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_vert.vs_i, sizeof(exp_vert.vs_i)) != 0) mis++;
            call_vtbl(&cpu, dev_va, 99u /* GetVSConstB */, {0u, c_buf_va, 16u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_vert.vs_b, sizeof(exp_vert.vs_b)) != 0) mis++;

            call_vtbl(&cpu, dev_va, 110u /* GetPSConstF */, {0u, c_buf_va, 224u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_pixel.ps_f, sizeof(exp_pixel.ps_f)) != 0) mis++;
            call_vtbl(&cpu, dev_va, 112u /* GetPSConstI */, {0u, c_buf_va, 16u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_pixel.ps_i, sizeof(exp_pixel.ps_i)) != 0) mis++;
            call_vtbl(&cpu, dev_va, 114u /* GetPSConstB */, {0u, c_buf_va, 16u});
            if (std::memcmp(DW8_PTR(c_buf_va), exp_pixel.ps_b, sizeof(exp_pixel.ps_b)) != 0) mis++;
            return mis;
        };

        FullSnap snap_a{}, snap_b{}, snap_c{};
        for (uint32_t round = 0u; round < kSbRounds; ++round) {
            gen_snap(snap_a);
            gen_snap(snap_b);
            const uint32_t mode = round % 4u;
            if (mode == 0u) {
                /* D3DSBT_ALL (1) + sb_Capture test on odd ALL rounds */
                apply_snap_to_dev(snap_a);
                wr32(out_va, 0u);
                call_vtbl(&cpu, dev_va, 59u /* CreateStateBlock */, {1u, out_va});
                uint32_t sb = rd32(out_va);
                if ((round & 4u) != 0u) {
                    gen_snap(snap_c);
                    apply_snap_to_dev(snap_c);
                    call_vtbl(&cpu, sb, 4u /* Capture */, {});
                    apply_snap_to_dev(snap_b);
                    call_vtbl(&cpu, sb, 5u /* Apply */, {});
                    sb_mismatches += verify_dev_matches(snap_c, snap_c, snap_c);
                } else {
                    apply_snap_to_dev(snap_b);
                    call_vtbl(&cpu, sb, 5u /* Apply */, {});
                    sb_mismatches += verify_dev_matches(snap_a, snap_a, snap_a);
                }
                call_vtbl(&cpu, sb, 2u, {});
            } else if (mode == 1u) {
                /* D3DSBT_PIXELSTATE (2): restores pixel state from A, leaves vertex & other state at B */
                apply_snap_to_dev(snap_a);
                wr32(out_va, 0u);
                call_vtbl(&cpu, dev_va, 59u, {2u, out_va});
                uint32_t sb = rd32(out_va);
                apply_snap_to_dev(snap_b);
                call_vtbl(&cpu, sb, 5u, {});
                sb_mismatches += verify_dev_matches(snap_a, snap_b, snap_b);
                call_vtbl(&cpu, sb, 2u, {});
            } else if (mode == 2u) {
                /* D3DSBT_VERTEXSTATE (3): restores vertex state from A, leaves pixel & other state at B */
                apply_snap_to_dev(snap_a);
                wr32(out_va, 0u);
                call_vtbl(&cpu, dev_va, 59u, {3u, out_va});
                uint32_t sb = rd32(out_va);
                apply_snap_to_dev(snap_b);
                call_vtbl(&cpu, sb, 5u, {});
                sb_mismatches += verify_dev_matches(snap_b, snap_a, snap_b);
                call_vtbl(&cpu, sb, 2u, {});
            } else {
                /* BeginStateBlock..EndStateBlock: recording MUST NOT mutate live state A until Apply! */
                apply_snap_to_dev(snap_a);
                call_vtbl(&cpu, dev_va, 60u /* BeginStateBlock */, {});
                apply_snap_to_dev(snap_b);
                wr32(out_va, 0u);
                call_vtbl(&cpu, dev_va, 61u /* EndStateBlock */, {out_va});
                uint32_t sb = rd32(out_va);
                /* Live state must still match snap_a! */
                sb_mismatches += verify_dev_matches(snap_a, snap_a, snap_a);
                /* Now Apply recorded block -> live state transitions cleanly to snap_b! */
                call_vtbl(&cpu, sb, 5u /* Apply */, {});
                sb_mismatches += verify_dev_matches(snap_b, snap_b, snap_b);
                call_vtbl(&cpu, sb, 2u, {});
            }
        }
        std::printf("  [StateBlock] rounds=%u mismatches=%u\n", kSbRounds, sb_mismatches);
        CHECK_M26B(sb_mismatches == 0u, "300-round randomized StateBlock capture/apply fuzz == 0 mismatches");

        for (uint32_t t : tex_pool) call_vtbl(&cpu, t, 2u, {});
        for (uint32_t v : vb_pool)  call_vtbl(&cpu, v, 2u, {});
        for (uint32_t ib : ib_pool) call_vtbl(&cpu, ib, 2u, {});
        call_vtbl(&cpu, vdecl_a, 2u, {});
        call_vtbl(&cpu, vdecl_b, 2u, {});
        call_vtbl(&cpu, vs_a, 2u, {});
        call_vtbl(&cpu, vs_b, 2u, {});
        call_vtbl(&cpu, ps_a, 2u, {});
        call_vtbl(&cpu, ps_b, 2u, {});
    }

    /* ========================================================================
     * 5. dev_Reset Full Live State + KTGL Constant + Gamma Reset Verification
     * ======================================================================== */
    {
        uint32_t ramp_va = dw8_heap_alloc(1536u, 1);
        auto *rp = static_cast<uint16_t *>(DW8_PTR(ramp_va));
        for (uint32_t i = 0; i < 768u; ++i) rp[i] = static_cast<uint16_t>((255u - (i & 255u)) * 257u);
        call_vtbl(&cpu, dev_va, 21u /* SetGammaRamp */, {0u, 0u, ramp_va});
        CHECK_M26B(b.gamma_is_identity == 0, "non-identity Gamma ramp active before Reset");

        const float dirty_f[4] = {42.0f, -17.0f, 3.5f, 1.0f};
        dw8_ktgl_const_set_vs_f(10u, dirty_f, 1u);
        dw8_ktgl_const_set_ps_f(12u, dirty_f, 1u);
        call_vtbl(&cpu, dev_va, 57u /* SetRenderState */, {7u /* ZENABLE */, 0u});
        call_vtbl(&cpu, dev_va, 57u, {58u /* STENCILMASK */, 0x0Fu});

        wr32(pp_va + 0x00u, 3040u);
        wr32(pp_va + 0x04u, 1904u);
        CHECK_M26B(call_vtbl(&cpu, dev_va, 16u /* Reset */, {pp_va}) == DW8_S_OK, "dev_Reset");

        call_vtbl(&cpu, dev_va, 58u /* GetRenderState */, {7u, out_va});
        CHECK_M26B(rd32(out_va) == 1u, "dev_Reset restored ZENABLE default == 1");
        call_vtbl(&cpu, dev_va, 58u, {58u, out_va});
        CHECK_M26B(rd32(out_va) == 0xFFFFFFFFu, "dev_Reset restored STENCILMASK default == 0xFFFFFFFF");
        CHECK_M26B(b.gamma_is_identity == 1, "dev_Reset restored identity Gamma ramp");
        const dw8_ktgl_const_state_t *kcs = dw8_ktgl_get_const_state();
        CHECK_M26B(kcs->vs_c[10][0] == 0.0f && kcs->ps_c[12][0] == 0.0f &&
                   kcs->vs_bool_mask == 0u && kcs->ps_bool_mask == 0u,
                   "dev_Reset zeroed KTGL cached VS/PS constants");
    }

    /* ========================================================================
     * 6. 2P Split-Screen Local Clear under DRS (sx, sy) (NEW-B06, RT-06)
     * ======================================================================== */
    {
        /* Enable DRS level 4 -> scene_rt = 1520x952, guest logical BB = 3040x1904 -> sx=0.5, sy=0.5 */
        CHECK_M26B(dw8_vk_set_drs_level(4, 1) == 1 &&
                   b.scene_rt.width == 1520u && b.scene_rt.height == 952u,
                   "DRS level 4 active (scene_rt=1520x952, sx=0.5, sy=0.5)");
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_begin_scene();

        /* Baseline black clear across full 3040x1904 */
        dw8_vk_set_scissor_enable(0);
        dw8_vk_set_viewport(0u, 0u, 3040u, 1904u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 3u, 0xFF000000u, 1.0f, 0u);

        /* P1 Left Half [0..1520) -> Red */
        dw8_vk_set_viewport(0u, 0u, 1520u, 1904u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 3u, 0xFFFF0000u, 0.25f, 0u);

        /* P2 Right Half [1520..3040) -> Blue (MUST NOT wipe P1!) */
        dw8_vk_set_viewport(1520u, 0u, 1520u, 1904u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 3u, 0xFF0000FFu, 0.75f, 0u);

        /* Intersected (rects[2] n P2_viewport[1520..3040] n scissor[1800,200..2800,1600]) -> Green
         * Logical intersection = [2000..2800) x [400..1200) -> DRS physical = [1000..1400) x [200..600) */
        dw8_vk_set_scissor(1, 1800, 200, 2800, 1600);
        const int32_t sub_rects[8] = {
            2000, 400, 3000, 1200, /* overlaps -> [2000..2800) x [400..1200) */
            100,  100, 600,  600   /* inside P1, disjoint from P2 viewport -> must be skipped! */
        };
        dw8_vk_clear(2u, sub_rects, 1u, 0xFF00FF00u, 1.0f, 0u);

        /* Completely disjoint clear rect -> empty intersection cleanly skipped (zero VUID-02682) */
        const int32_t disjoint_rect[4] = {0, 0, 200, 200};
        dw8_vk_clear(1u, disjoint_rect, 1u, 0xFFFFFFFFu, 1.0f, 0u);
        dw8_vk_set_scissor_enable(0);
        dw8_vk_end_scene();

        std::vector<uint8_t> scene_px;
        CHECK_M26B(readback_tex_obj_rgba8(b.scene_rt, scene_px), "readback DRS-scaled 1520x952 scene_rt");
        auto px_at = [&](uint32_t x, uint32_t y) -> const uint8_t * {
            return scene_px.data() + (static_cast<size_t>(y) * 1520u + x) * 4u;
        };
        const uint8_t *p_left  = px_at(300u, 476u);  /* P1 Red */
        const uint8_t *p_edgeL = px_at(758u, 476u);  /* Just left of split (x=760) -> Red */
        const uint8_t *p_edgeR = px_at(762u, 476u);  /* Just right of split (x=760) -> Blue */
        const uint8_t *p_subG  = px_at(1200u, 400u); /* Inside [1000..1400)x[200..600) -> Green */
        const uint8_t *p_outB  = px_at(1450u, 400u); /* Outside scissor x>=1400 -> Blue */
        CHECK_M26B(p_left[0] > 250 && p_left[1] < 5 && p_left[2] < 5 &&
                   p_edgeL[0] > 250 && p_edgeL[2] < 5 &&
                   p_edgeR[2] > 250 && p_edgeR[0] < 5 &&
                   p_subG[1] > 250 && p_subG[0] < 5 && p_subG[2] < 5 &&
                   p_outB[2] > 250 && p_outB[1] < 5,
                   "2P split-screen local Clear + DRS (sx,sy) + scissor/rect intersection strictly isolated");
        CHECK_M26B(dw8_vk_get_vuid_count() == 0ULL, "Zero VUIDs after 2P split-screen DRS local Clear");
        dw8_vk_set_drs_level(0, 1);
    }

    /* Common shaders & vertex decl for GPU feature + PSNR tests */
    constexpr uint32_t kVdeclPosUv = 0x726B0001u;
    constexpr uint32_t kVsPosUv    = 0x726B0002u;
    constexpr uint32_t kPsConstC0  = 0x726B0003u;
    constexpr uint32_t kPsTexAddC0 = 0x726B0004u;
    constexpr uint32_t kPsTexCopy  = 0x726B0005u;

    {
        const uint8_t elems[24] = {
            0, 0,  0, 0, 3 /* FLOAT4 */, 0, 0 /* POSITION */, 0,
            0, 0, 16, 0, 1 /* FLOAT2 */, 0, 5 /* TEXCOORD */, 0,
            0xFF, 0, 0, 0, 17, 0, 0, 0
        };
        CHECK_M26B(dw8_vk_create_vertex_decl(kVdeclPosUv, elems, 3u) == 1, "create kVdeclPosUv");

        const uint32_t vs_bc[] = {
            0xFFFE0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(1, 0),
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 1),
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(6, 0),
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(6, 1),
            d3d_op(0x0001, 2), d3d_dst(6, 0), d3d_src(1, 0),
            d3d_op(0x0001, 2), d3d_dst(6, 1), d3d_src(1, 1),
            0x0000FFFFu
        };
        const uint32_t ps_c0_bc[] = {
            0xFFFF0300u,
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(2, 0), /* mov oC0, c0 */
            0x0000FFFFu
        };
        const uint32_t ps_tex_add_bc[] = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2 /* 2D */), d3d_dst(10, 0),
            d3d_op(0x0042, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(10, 0), /* texld r0, v0, s0 */
            d3d_op(0x0002, 3), d3d_dst(8, 0), d3d_src(0, 0), d3d_src(2, 0),  /* add oC0, r0, c0 */
            0x0000FFFFu
        };
        const uint32_t ps_tex_bc[] = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2 /* 2D */), d3d_dst(10, 0),
            d3d_op(0x0042, 3), d3d_dst(8, 0), d3d_src(1, 0), d3d_src(10, 0), /* texld oC0, v0, s0 */
            0x0000FFFFu
        };
        CHECK_M26B(dw8_vk_create_shader(kVsPosUv, vs_bc, sizeof(vs_bc) / 4u, 0) == 1 &&
                   dw8_vk_create_shader(kPsConstC0, ps_c0_bc, sizeof(ps_c0_bc) / 4u, 1) == 1 &&
                   dw8_vk_create_shader(kPsTexAddC0, ps_tex_add_bc, sizeof(ps_tex_add_bc) / 4u, 1) == 1 &&
                   dw8_vk_create_shader(kPsTexCopy, ps_tex_bc, sizeof(ps_tex_bc) / 4u, 1) == 1,
                   "create M2.6b test shaders");
    }

    auto set_ps_c0 = [](float r, float g, float bl, float a) {
        const float c[4] = {r, g, bl, a};
        dw8_vk_set_shader_const_f(1, 0u, c, 1u);
    };
    auto draw_quad_ndc = [&](float x0, float y0, float x1, float y1, float z = 0.5f,
                             float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f,
                             bool ccw = false) {
        /* Note: negative viewport height flips Y so NDC (-1,+1)->top-left, (+1,-1)->bottom-right;
         * CW in D3D9 screen space = {TL, TR, BL} & {TR, BR, BL}. */
        PosColUvVert q[6];
        if (!ccw) {
            q[0] = {x0, y1, z, 1.0f, u0, v0};
            q[1] = {x1, y1, z, 1.0f, u1, v0};
            q[2] = {x0, y0, z, 1.0f, u0, v1};
            q[3] = {x1, y1, z, 1.0f, u1, v0};
            q[4] = {x1, y0, z, 1.0f, u1, v1};
            q[5] = {x0, y0, z, 1.0f, u0, v1};
        } else {
            q[0] = {x0, y1, z, 1.0f, u0, v0};
            q[1] = {x0, y0, z, 1.0f, u0, v1};
            q[2] = {x1, y1, z, 1.0f, u1, v0};
            q[3] = {x1, y1, z, 1.0f, u1, v0};
            q[4] = {x0, y0, z, 1.0f, u0, v1};
            q[5] = {x1, y0, z, 1.0f, u1, v1};
        }
        dw8_vk_draw_primitive_up(4u, 2u, q, sizeof(PosColUvVert));
    };

    /* ========================================================================
     * 7. Frozen 64B "D8V2" Two-Sided Stencil (bits 6..22) + Dynamic Stencil Masks
     *    + Dynamic BLEND_CONSTANTS & Blend Factors 12/13/14/15 (NEW-B07, RT-06)
     * ======================================================================== */
    {
        constexpr uint32_t kRtSten = 0x726B0010u;
        constexpr uint32_t kDsSten = 0x726B0011u;
        CHECK_M26B(dw8_vk_create_render_target_surface(kRtSten, 128u, 128u, 21u /* A8R8G8B8 */, 0) == 1 &&
                   dw8_vk_create_render_target_surface(kDsSten, 128u, 128u, 75u /* D24S8 */, 1) == 1,
                   "create 128x128 color + D24S8 surfaces");

        dw8_vk_set_render_target(0u, kRtSten);
        dw8_vk_set_depth_stencil(kDsSten);
        dw8_vk_set_viewport(0u, 0u, 128u, 128u, 0.0f, 1.0f);
        dw8_vk_set_vertex_decl(kVdeclPosUv);
        dw8_vk_set_shader(kVsPosUv, 0);
        dw8_vk_set_shader(kPsConstC0, 1);

        dw8_vk_begin_scene();
        /* Clear color dark gray (20,20,20), Z=1.0, Stencil=0x50 */
        dw8_vk_clear(0u, nullptr, 7u, 0xFF141414u, 1.0f, 0x50u);

        /* Pass 1: Two-sided stencil write with dynamic STENCILWRITEMASK = 0x0F (upper nibble 0x50 untouched!)
         *   CW (front) on left [-0.8..-0.2]: REPLACE (3) with REF=0xAB -> (0x50 & 0xF0) | (0xAB & 0x0F) = 0x5B
         *   CCW (back) on right [0.2..0.8] : INVERT  (6)               -> 0x50 ^ 0x0F = 0x5F */
        dw8_vk_set_render_state(7u  /* ZENABLE */, 0u);
        dw8_vk_set_render_state(14u /* ZWRITEENABLE */, 0u);
        dw8_vk_set_render_state(22u /* CULLMODE */, 1u /* NONE */);
        dw8_vk_set_render_state(27u /* ALPHABLENDENABLE */, 0u);
        dw8_vk_set_render_state(168u /* COLORWRITEENABLE */, 0u);
        dw8_vk_set_render_state(52u /* STENCILENABLE */, 1u);
        dw8_vk_set_render_state(185u /* TWOSIDEDSTENCILMODE */, 1u);
        dw8_vk_set_render_state(56u /* STENCILFUNC */, 8u /* ALWAYS */);
        dw8_vk_set_render_state(53u /* STENCILFAIL */, 1u /* KEEP */);
        dw8_vk_set_render_state(54u /* STENCILZFAIL */, 1u /* KEEP */);
        dw8_vk_set_render_state(55u /* STENCILPASS */, 3u /* REPLACE */);
        dw8_vk_set_render_state(189u /* CCW_STENCILFUNC */, 8u /* ALWAYS */);
        dw8_vk_set_render_state(186u /* CCW_STENCILFAIL */, 1u /* KEEP */);
        dw8_vk_set_render_state(187u /* CCW_STENCILZFAIL */, 1u /* KEEP */);
        dw8_vk_set_render_state(188u /* CCW_STENCILPASS */, 6u /* INVERT */);
        dw8_vk_set_render_state(57u /* STENCILREF */, 0xABu);
        dw8_vk_set_render_state(58u /* STENCILMASK */, 0xFFu);
        dw8_vk_set_render_state(59u /* STENCILWRITEMASK */, 0x0Fu);

        set_ps_c0(0.0f, 0.0f, 0.0f, 1.0f);
        draw_quad_ndc(-0.8f, -0.6f, -0.2f, 0.6f, 0.5f, 0, 0, 1, 1, false /* CW */);
        draw_quad_ndc( 0.2f, -0.6f,  0.8f, 0.6f, 0.5f, 0, 0, 1, 1, true  /* CCW */);

        /* Verify PsoKey packed two-sided stencil strictly into depth_stencil_key[6..22] */
        bool found_twosided_key = false;
        const uint32_t exp_ts_bits =
            (1u << 6) | (8u << 7) | (1u << 11) | (1u << 15) | (6u << 19);
        for (const auto &kv : b.pso_cache) {
            if ((kv.first.depth_stencil_key & 0x007FFFC0u) == exp_ts_bits &&
                (kv.first.depth_stencil_key >> 23) == 0u) {
                found_twosided_key = true;
                break;
            }
        }
        CHECK_M26B(found_twosided_key, "PsoKey::depth_stencil_key[6..22] holds exact 17-bit two-sided stencil");

        /* Pass 2: Single-sided stencil EQUAL with dynamic STENCILMASK = 0x0F (ignores upper 0x50!) */
        dw8_vk_set_render_state(185u /* TWOSIDEDSTENCILMODE */, 0u);
        dw8_vk_set_render_state(168u /* COLORWRITEENABLE */, 0xFu);
        dw8_vk_set_render_state(56u  /* STENCILFUNC */, 3u /* EQUAL */);
        dw8_vk_set_render_state(55u  /* STENCILPASS */, 1u /* KEEP */);
        dw8_vk_set_render_state(58u  /* STENCILMASK */, 0x0Fu);
        dw8_vk_set_render_state(59u  /* STENCILWRITEMASK */, 0x00u);

        /* REF = 0x0B -> matches 0x5B under mask 0x0F -> lights CW left box Yellow (255,220,0) */
        dw8_vk_set_render_state(57u /* STENCILREF */, 0x0Bu);
        set_ps_c0(1.0f, 220.0f / 255.0f, 0.0f, 1.0f);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f);

        /* REF = 0x0F -> matches 0x5F under mask 0x0F -> lights CCW right box Cyan (0,220,255) */
        dw8_vk_set_render_state(57u /* STENCILREF */, 0x0Fu);
        set_ps_c0(0.0f, 220.0f / 255.0f, 1.0f, 1.0f);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f);

        /* Pass 3: Dynamic BLENDFACTOR (14/15) + BOTHSRCALPHA (12) + BOTHINVSRCALPHA (13) on top strip */
        dw8_vk_set_render_state(52u /* STENCILENABLE */, 0u);
        dw8_vk_set_render_state(27u /* ALPHABLENDENABLE */, 1u);
        dw8_vk_set_render_state(171u /* BLENDOP */, 1u /* ADD */);
        dw8_vk_set_render_state(19u /* SRCBLEND */, 14u /* BLENDFACTOR */);
        dw8_vk_set_render_state(20u /* DESTBLEND */, 15u /* INVBLENDFACTOR */);

        /* First draw builds the BLENDFACTOR PSO; changing RS[193] dynamically MUST NOT miss PSO! */
        dw8_vk_set_render_state(193u /* BLENDFACTOR */, 0xFF8040C0u); /* R=0.502, G=0.251, B=0.753 */
        set_ps_c0(200.0f / 255.0f, 100.0f / 255.0f, 80.0f / 255.0f, 1.0f);
        draw_quad_ndc(-0.95f, 0.70f, -0.50f, 0.95f);

        const uint64_t misses_before_dyn_bf = b.telemetry.pso_misses;
        dw8_vk_set_render_state(193u /* BLENDFACTOR */, 0xFFC08040u); /* R=0.753, G=0.502, B=0.251 */
        draw_quad_ndc(-0.45f, 0.70f, -0.05f, 0.95f);
        CHECK_M26B(b.telemetry.pso_misses == misses_before_dyn_bf,
                   "Dynamic RS[193] BLENDFACTOR update emitted vkCmdSetBlendConstants with 0 new PSO misses");

        /* D3DBLEND_BOTHSRCALPHA (12) -> src=SRCALPHA, dst=INVSRCALPHA with src_a=0.5 */
        dw8_vk_set_render_state(19u /* SRCBLEND */, 12u /* BOTHSRCALPHA */);
        dw8_vk_set_render_state(20u /* DESTBLEND */, 1u);
        set_ps_c0(1.0f, 0.0f, 0.5f, 0.5f);
        draw_quad_ndc(0.05f, 0.70f, 0.45f, 0.95f);

        /* D3DBLEND_BOTHINVSRCALPHA (13) -> src=INVSRCALPHA (0.75), dst=SRCALPHA (0.25) with src_a=0.25 */
        dw8_vk_set_render_state(19u /* SRCBLEND */, 13u /* BOTHINVSRCALPHA */);
        set_ps_c0(0.0f, 1.0f, 0.0f, 0.25f);
        draw_quad_ndc(0.50f, 0.70f, 0.95f, 0.95f);

        dw8_vk_set_render_state(27u, 0u);
        dw8_vk_set_render_state(58u, 0xFFFFFFFFu);
        dw8_vk_set_render_state(59u, 0xFFFFFFFFu);
        dw8_vk_end_scene();

        std::vector<uint8_t> px;
        CHECK_M26B(readback_rt_id_rgba8(kRtSten, px), "readback two-sided stencil + blend RT");
        auto at = [&](uint32_t x, uint32_t y) -> const uint8_t * {
            return px.data() + (static_cast<size_t>(y) * 128u + x) * 4u;
        };
        const uint8_t *p_cw  = at(32u, 64u);  /* CW Yellow (255,220,0) */
        const uint8_t *p_mid = at(64u, 64u);  /* Background (20,20,20) */
        const uint8_t *p_ccw = at(96u, 64u);  /* CCW Cyan (0,220,255) */
        const uint8_t *p_bf1 = at(18u, 10u);  /* BLENDFACTOR #1: 200*0.502 + 20*0.498 = 110, 100*0.251+20*0.749=40, 80*0.753+20*0.247=65 */
        const uint8_t *p_bf2 = at(48u, 10u);  /* BLENDFACTOR #2: 200*0.753 + 20*0.247 = 156, 100*0.502+20*0.498=60, 80*0.251+20*0.749=35 */
        const uint8_t *p_b12 = at(80u, 10u);  /* BOTHSRCALPHA: 255*0.5 + 20*0.5 = 138, 10, 128*0.5+10=74 */
        const uint8_t *p_b13 = at(110u, 10u); /* BOTHINVSRCALPHA: 20*0.25 = 5, 255*0.75 + 20*0.25 = 196, 5 */
        CHECK_M26B(p_cw[0] > 245 && p_cw[1] > 210 && p_cw[2] < 10 &&
                   p_mid[0] == 20 && p_mid[1] == 20 && p_mid[2] == 20 &&
                   p_ccw[0] < 10 && p_ccw[1] > 210 && p_ccw[2] > 245,
                   "Two-sided stencil (CW vs CCW) + dynamic compare/write masks (0x0F) pixel-exact");
        CHECK_M26B(std::abs(int(p_bf1[0]) - 110) <= 3 && std::abs(int(p_bf1[1]) - 40) <= 3 && std::abs(int(p_bf1[2]) - 65) <= 3 &&
                   std::abs(int(p_bf2[0]) - 156) <= 3 && std::abs(int(p_bf2[1]) - 60) <= 3 && std::abs(int(p_bf2[2]) - 35) <= 3 &&
                   std::abs(int(p_b12[0]) - 138) <= 3 && std::abs(int(p_b13[1]) - 196) <= 3,
                   "Dynamic BLEND_CONSTANTS (14/15) & BOTHSRCALPHA/BOTHINVSRCALPHA (12/13) pixel-exact");
        CHECK_M26B(dw8_vk_get_vuid_count() == 0ULL, "Zero VUIDs after two-sided stencil & dynamic blend");

        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_release_resource(kRtSten);
        dw8_vk_release_resource(kDsSten);
    }

    /* ========================================================================
     * 8. Lazy Color RT Snapshot under DRS Scaling (DW8_VK_RT_SNAPSHOT)
     * ======================================================================== */
    {
        constexpr uint32_t kRtSnap = 0x726B0020u;
        CHECK_M26B(dw8_vk_create_texture(kRtSnap, 128u, 128u, 1u, 1u /* RT */, 21u, 0u) == 1,
                   "create kRtSnap");
        /* Simulate DRS-scaled RT where guest logical dims are 256x256 and physical dims are 128x128 (sx=0.5, sy=0.5) */
        b.textures[kRtSnap].guest_w = 256u;
        b.textures[kRtSnap].guest_h = 256u;

        dw8_vk_set_render_target(0u, kRtSnap);
        dw8_vk_set_depth_stencil(0xFFFFFFFFu);
        dw8_vk_set_vertex_decl(kVdeclPosUv);
        dw8_vk_set_shader(kVsPosUv, 0);
        dw8_vk_set_sampler_state(0u, 5u, 1u /* POINT */);
        dw8_vk_set_sampler_state(0u, 6u, 1u /* POINT */);

        dw8_vk_begin_scene();
        dw8_vk_set_viewport(0u, 0u, 256u, 256u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 1u, 0xFF102030u, 1.0f, 0u);

        /* Clear Top-Left logical quadrant [0..128)x[0..128) -> physical [0..64)x[0..64) to Orange (200, 100, 20) */
        dw8_vk_set_viewport(0u, 0u, 128u, 128u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 1u, 0xFFC86414u, 1.0f, 0u);

        /* Bind kRtSnap SIMULTANEOUSLY as RenderTarget(0) AND Texture(0), draw into Top-Right quadrant
         * sampling Top-Left UV (0.25, 0.25) and adding c0=(+20, +80, +40)/255 -> expected (220, 180, 60) */
        dw8_vk_set_viewport(128u, 0u, 128u, 128u, 0.0f, 1.0f);
        dw8_vk_set_texture(0u, kRtSnap);
        dw8_vk_set_shader(kPsTexAddC0, 1);
        set_ps_c0(20.0f / 255.0f, 80.0f / 255.0f, 40.0f / 255.0f, 0.0f);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f, 0.25f, 0.25f, 0.25f, 0.25f);

        /* Kill-switch DW8_VK_RT_SNAPSHOT=0 -> binds dummy_white_tex (255,255,255) on Bottom-Left */
        setenv("DW8_VK_RT_SNAPSHOT", "0", 1);
        dw8_vk_set_viewport(0u, 128u, 128u, 128u, 0.0f, 1.0f);
        dw8_vk_set_shader(kPsTexCopy, 1);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f, 0.25f, 0.25f, 0.25f, 0.25f);
        setenv("DW8_VK_RT_SNAPSHOT", "1", 1);

        dw8_vk_set_texture(0u, 0u);
        dw8_vk_end_scene();

        std::vector<uint8_t> snap_px;
        CHECK_M26B(readback_rt_id_rgba8(kRtSnap, snap_px), "readback lazy Color RT snapshot");
        const uint8_t *p_tl = snap_px.data() + (32u * 128u + 32u) * 4u; /* Orange (200,100,20) */
        const uint8_t *p_tr = snap_px.data() + (32u * 128u + 96u) * 4u; /* Sampled+Add (220,180,60) */
        const uint8_t *p_bl = snap_px.data() + (96u * 128u + 32u) * 4u; /* env=0 dummy white (255,255,255) */
        CHECK_M26B(std::abs(int(p_tl[0]) - 200) <= 2 && std::abs(int(p_tl[1]) - 100) <= 2 && std::abs(int(p_tl[2]) - 20) <= 2 &&
                   std::abs(int(p_tr[0]) - 220) <= 2 && std::abs(int(p_tr[1]) - 180) <= 2 && std::abs(int(p_tr[2]) - 60) <= 2 &&
                   p_bl[0] == 255u && p_bl[1] == 255u && p_bl[2] == 255u,
                   "Lazy Color RT Snapshot under DRS (sx,sy) + DW8_VK_RT_SNAPSHOT=0 fallback pixel-exact");
        CHECK_M26B(dw8_vk_get_vuid_count() == 0ULL,
                   "Zero feedback-loop VUIDs with zero VK_EXT_attachment_feedback_loop_layout");
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_release_resource(kRtSnap);
    }

    /* ========================================================================
     * 9. Format-Aware Depth Bias (D16 -> 2^16, D24S8 -> 2^24, D32F -> 2^23)
     * ======================================================================== */
    {
        CHECK_M26B(dw8_vk_depth_bias_scale_for_format(VK_FORMAT_D16_UNORM) == 65536.0f &&
                   dw8_vk_depth_bias_scale_for_format(VK_FORMAT_D24_UNORM_S8_UINT) == 16777216.0f &&
                   dw8_vk_depth_bias_scale_for_format(VK_FORMAT_X8_D24_UNORM_PACK32) == 16777216.0f &&
                   dw8_vk_depth_bias_scale_for_format(VK_FORMAT_D32_SFLOAT) == 8388608.0f &&
                   dw8_vk_depth_bias_scale_for_format(VK_FORMAT_D32_SFLOAT_S8_UINT) == 8388608.0f,
                   "dw8_vk_depth_bias_scale_for_format exact 2^16 / 2^24 / 2^23 scales");

        const uint32_t kDepthFmts[3] = {80u /* D3DFMT_D16 */, 75u /* D3DFMT_D24S8 */, 82u /* D3DFMT_D32F_LOCKABLE */};
        for (int fi = 0; fi < 3; ++fi) {
            const uint32_t rt_id = 0x726B0030u + static_cast<uint32_t>(fi * 2);
            const uint32_t ds_id = rt_id + 1u;
            CHECK_M26B(dw8_vk_create_render_target_surface(rt_id, 64u, 64u, 21u, 0) == 1 &&
                       dw8_vk_create_render_target_surface(ds_id, 64u, 64u, kDepthFmts[fi], 1) == 1,
                       "create RT + format-specific Depth surface");

            dw8_vk_set_render_target(0u, rt_id);
            dw8_vk_set_depth_stencil(ds_id);
            dw8_vk_set_viewport(0u, 0u, 64u, 64u, 0.0f, 1.0f);
            dw8_vk_set_vertex_decl(kVdeclPosUv);
            dw8_vk_set_shader(kVsPosUv, 0);
            dw8_vk_set_shader(kPsConstC0, 1);
            dw8_vk_set_render_state(7u  /* ZENABLE */, 1u);
            dw8_vk_set_render_state(14u /* ZWRITEENABLE */, 1u);
            dw8_vk_set_render_state(23u /* ZFUNC */, 2u /* LESS */);
            dw8_vk_set_render_state(195u /* DEPTHBIAS */, f2u(0.0f));
            dw8_vk_set_render_state(175u /* SLOPESCALEDEPTHBIAS */, f2u(0.0f));

            dw8_vk_begin_scene();
            dw8_vk_clear(0u, nullptr, 3u, 0xFF000000u, 1.0f, 0u);

            /* Base Red quad at z = 0.5f */
            set_ps_c0(1.0f, 0.0f, 0.0f, 1.0f);
            draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);

            /* Left half: coplanar Green quad at z = 0.5f with DEPTHBIAS = 0 -> FAILS ZFUNC=LESS -> stays Red */
            set_ps_c0(0.0f, 1.0f, 0.0f, 1.0f);
            draw_quad_ndc(-1.0f, -1.0f, 0.0f, 1.0f, 0.5f);

            /* Right half: coplanar Green quad at z = 0.5f with DEPTHBIAS = -0.0001f -> PASSES ZFUNC=LESS -> Green */
            dw8_vk_set_render_state(195u /* DEPTHBIAS */, f2u(-0.0001f));
            draw_quad_ndc(0.0f, -1.0f, 1.0f, 1.0f, 0.5f);
            dw8_vk_set_render_state(195u /* DEPTHBIAS */, f2u(0.0f));
            dw8_vk_end_scene();

            std::vector<uint8_t> dpx;
            CHECK_M26B(readback_rt_id_rgba8(rt_id, dpx), "readback depth-bias RT");
            const uint8_t *p_unbiased = dpx.data() + (32u * 64u + 16u) * 4u;
            const uint8_t *p_biased   = dpx.data() + (32u * 64u + 48u) * 4u;
            CHECK_M26B(p_unbiased[0] > 250 && p_unbiased[1] < 5 &&
                       p_biased[1] > 250 && p_biased[0] < 5,
                       "Coplanar decal depth bias passed across D16 / D24S8 / D32F");
            CHECK_M26B(dw8_vk_get_vuid_count() == 0ULL, "Zero VUIDs across D16 / D24S8 / D32F depth formats");

            dw8_vk_set_render_target(0u, 0u);
            dw8_vk_set_depth_stencil(0u);
            dw8_vk_release_resource(rt_id);
            dw8_vk_release_resource(ds_id);
        }
        dw8_vk_set_render_state(23u /* ZFUNC */, 4u /* LESSEQUAL */);
    }

    /* ========================================================================
     * 10. Post-Upscale 256x3 Gamma LUT (DW8_VK_GAMMA_LUT)
     * ======================================================================== */
    {
        /* (a) Identity ramp bypass under DRS level 2 (2280x1428 -> 3040x1904 SPATIAL_CR_CAS) */
        dw8_vk_set_gamma_ramp(0u, nullptr);
        CHECK_M26B(b.gamma_is_identity == 1 && b.gamma_out_rt.image == VK_NULL_HANDLE,
                   "identity Gamma ramp initialized cleanly");
        dw8_vk_set_drs_level(2, 1);
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_begin_scene();
        dw8_vk_set_viewport(0u, 0u, 3040u, 1904u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 3u, 0xFF808080u, 1.0f, 0u);
        dw8_vk_end_scene();
        CHECK_M26B(dw8_vk_present_frame(0u, 0u, 1u) == 1, "present_frame with identity Gamma ramp");
        CHECK_M26B(b.gamma_out_rt.image == VK_NULL_HANDLE,
                   "identity Gamma ramp strictly bypassed post-upscale LUT pass");

        /* (b) Asymmetric 256x3 R/G/B Gamma curve applied AFTER SPATIAL_CR_CAS at 3040x1904 */
        uint32_t ramp_va = dw8_heap_alloc(1536u, 1);
        auto *ramp = static_cast<uint16_t *>(DW8_PTR(ramp_va));
        for (uint32_t i = 0; i < 256u; ++i) {
            double x = static_cast<double>(i) / 255.0;
            ramp[0 * 256u + i] = static_cast<uint16_t>(std::lround(std::pow(x, 0.65) * 65535.0));
            ramp[1 * 256u + i] = static_cast<uint16_t>(i * 257u);
            ramp[2 * 256u + i] = static_cast<uint16_t>(std::lround(std::pow(x, 1.45) * 65535.0));
        }
        call_vtbl(&cpu, dev_va, 21u /* SetGammaRamp */, {0u, 0u, ramp_va});
        CHECK_M26B(b.gamma_is_identity == 0, "asymmetric 256x3 Gamma ramp marked non-identity");

        dw8_vk_begin_scene();
        dw8_vk_set_viewport(0u, 0u, 3040u, 1904u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 3u, 0xFF808080u, 1.0f, 0u);
        dw8_vk_end_scene();
        CHECK_M26B(dw8_vk_present_frame(0u, 0u, 2u) == 1, "present_frame with active 256x3 Gamma LUT");
        CHECK_M26B(b.gamma_out_rt.image != VK_NULL_HANDLE &&
                   b.gamma_out_rt.width == 3040u && b.gamma_out_rt.height == 1904u &&
                   b.gamma_lut_tex.width == 256u && b.gamma_lut_tex.height == 3u,
                   "256x3 Gamma LUT executed AFTER SPATIAL_CR_CAS at full 3040x1904 output");

        std::vector<uint8_t> gpx;
        CHECK_M26B(readback_tex_obj_rgba8(b.gamma_out_rt, gpx), "readback 3040x1904 gamma_out_rt");
        const uint8_t *gp = gpx.data() + (952u * 3040u + 1520u) * 4u;
        const int exp_r = static_cast<int>(std::lround(std::pow(128.0 / 255.0, 0.65) * 255.0));
        const int exp_g = 128;
        const int exp_b = static_cast<int>(std::lround(std::pow(128.0 / 255.0, 1.45) * 255.0));
        CHECK_M26B(std::abs(int(gp[0]) - exp_r) <= 2 &&
                   std::abs(int(gp[1]) - exp_g) <= 2 &&
                   std::abs(int(gp[2]) - exp_b) <= 2,
                   "Post-upscale 256x3 Gamma LUT per-channel R/G/B curve exact within +/-2 LSB");

        /* (c) DW8_VK_GAMMA_LUT=0 fuse bypass */
        setenv("DW8_VK_GAMMA_LUT", "0", 1);
        dw8_vk_begin_scene();
        dw8_vk_clear(0u, nullptr, 3u, 0xFF404040u, 1.0f, 0u);
        dw8_vk_end_scene();
        CHECK_M26B(dw8_vk_present_frame(0u, 0u, 3u) == 1, "present_frame with DW8_VK_GAMMA_LUT=0");
        std::vector<uint8_t> cpx;
        CHECK_M26B(readback_tex_obj_rgba8(b.composite_rt, cpx), "readback composite_rt");
        const uint8_t *cp = cpx.data() + (952u * 3040u + 1520u) * 4u;
        CHECK_M26B(std::abs(int(cp[0]) - 64) <= 2 && std::abs(int(cp[1]) - 64) <= 2 && std::abs(int(cp[2]) - 64) <= 2,
                   "DW8_VK_GAMMA_LUT=0 bypass leaves composite_rt linear");

        setenv("DW8_VK_GAMMA_LUT", "1", 1);
        dw8_vk_set_gamma_ramp(0u, nullptr);
        dw8_vk_set_drs_level(0, 1);
        CHECK_M26B(dw8_vk_get_vuid_count() == 0ULL, "Zero VUIDs after Post-Upscale 256x3 Gamma LUT tests");
    }

    /* ========================================================================
     * 11. PSNR Check A: Multi-Feature Offline Synthetic Scene vs CPU Reference
     *     (2P Clear + Two-Sided Stencil + BLENDFACTOR + Lazy RT Snapshot + Gamma)
     * ======================================================================== */
    double synthetic_psnr_db = 0.0;
    {
        constexpr uint32_t kSynW  = 512u;
        constexpr uint32_t kSynH  = 512u;
        constexpr uint32_t kSynRt = 0x726B0040u;
        constexpr uint32_t kSynDs = 0x726B0041u;
        CHECK_M26B(dw8_vk_create_texture(kSynRt, kSynW, kSynH, 1u, 1u, 21u, 0u) == 1 &&
                   dw8_vk_create_render_target_surface(kSynDs, kSynW, kSynH, 75u, 1) == 1,
                   "create 512x512 synthetic scene RT + DS");

        dw8_vk_set_render_target(0u, kSynRt);
        dw8_vk_set_depth_stencil(kSynDs);
        dw8_vk_set_vertex_decl(kVdeclPosUv);
        dw8_vk_set_shader(kVsPosUv, 0);
        dw8_vk_set_shader(kPsConstC0, 1);
        dw8_vk_set_render_state(7u, 0u);
        dw8_vk_set_render_state(14u, 0u);
        dw8_vk_set_render_state(22u, 1u);

        dw8_vk_begin_scene();
        /* 1. 2P split-screen Clears: Left [0..256) = (36, 68, 124), Right [256..512) = (116, 52, 44) */
        dw8_vk_set_scissor_enable(0);
        dw8_vk_set_viewport(0u, 0u, 256u, 512u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 7u, 0xFF24447Cu, 1.0f, 0x20u);
        dw8_vk_set_viewport(256u, 0u, 256u, 512u, 0.0f, 1.0f);
        dw8_vk_clear(0u, nullptr, 7u, 0xFF74342Cu, 1.0f, 0x20u);

        /* Scissored sub-rect clear banner [96..416) x [32..96) = (232, 188, 64) */
        dw8_vk_set_viewport(0u, 0u, 512u, 512u, 0.0f, 1.0f);
        dw8_vk_set_scissor(1, 96, 32, 416, 96);
        const int32_t banner_r[4] = {64, 16, 448, 112};
        dw8_vk_clear(1u, banner_r, 1u, 0xFFE8BC40u, 1.0f, 0u);
        dw8_vk_set_scissor_enable(0);

        /* 2. Two-sided stencil mask (write mask 0x0F):
         *    CW box [64..192)x[144..336) -> stencil 0x25; CCW box [320..448)x[144..336) -> stencil 0x2F */
        dw8_vk_set_render_state(168u, 0u);
        dw8_vk_set_render_state(52u, 1u);
        dw8_vk_set_render_state(185u, 1u);
        dw8_vk_set_render_state(56u, 8u);
        dw8_vk_set_render_state(53u, 1u);
        dw8_vk_set_render_state(54u, 1u);
        dw8_vk_set_render_state(55u, 3u /* REPLACE */);
        dw8_vk_set_render_state(189u, 8u);
        dw8_vk_set_render_state(186u, 1u);
        dw8_vk_set_render_state(187u, 1u);
        dw8_vk_set_render_state(188u, 6u /* INVERT */);
        dw8_vk_set_render_state(57u, 0x05u);
        dw8_vk_set_render_state(58u, 0x0Fu);
        dw8_vk_set_render_state(59u, 0x0Fu);
        auto px_to_ndc_x = [](int x) { return (static_cast<float>(x) / 256.0f) - 1.0f; };
        auto px_to_ndc_y = [](int y) { return 1.0f - (static_cast<float>(y) / 256.0f); };
        draw_quad_ndc(px_to_ndc_x(64),  px_to_ndc_y(336), px_to_ndc_x(192), px_to_ndc_y(144), 0.5f, 0, 0, 1, 1, false);
        draw_quad_ndc(px_to_ndc_x(320), px_to_ndc_y(336), px_to_ndc_x(448), px_to_ndc_y(144), 0.5f, 0, 0, 1, 1, true);

        dw8_vk_set_render_state(185u, 0u);
        dw8_vk_set_render_state(168u, 0xFu);
        dw8_vk_set_render_state(56u, 3u /* EQUAL */);
        dw8_vk_set_render_state(55u, 1u);
        dw8_vk_set_render_state(59u, 0u);
        dw8_vk_set_render_state(57u, 0x05u);
        set_ps_c0(80.0f / 255.0f, 220.0f / 255.0f, 160.0f / 255.0f, 1.0f);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f);

        dw8_vk_set_render_state(57u, 0x0Fu);
        set_ps_c0(220.0f / 255.0f, 120.0f / 255.0f, 240.0f / 255.0f, 1.0f);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f);
        dw8_vk_set_render_state(52u, 0u);
        dw8_vk_set_render_state(58u, 0xFFFFFFFFu);
        dw8_vk_set_render_state(59u, 0xFFFFFFFFu);

        /* 3. Dynamic BLENDFACTOR overlay across [128..384) x [240..420) */
        dw8_vk_set_render_state(27u, 1u);
        dw8_vk_set_render_state(19u, 14u /* BLENDFACTOR */);
        dw8_vk_set_render_state(20u, 15u /* INVBLENDFACTOR */);
        dw8_vk_set_render_state(193u, 0xFF60A0C0u); /* bf = (96, 160, 192)/255 */
        set_ps_c0(240.0f / 255.0f, 200.0f / 255.0f, 100.0f / 255.0f, 1.0f);
        draw_quad_ndc(px_to_ndc_x(128), px_to_ndc_y(420), px_to_ndc_x(384), px_to_ndc_y(240));
        dw8_vk_set_render_state(27u, 0u);

        /* 4. Lazy Color RT Snapshot self-copy badge [208..304) x [432..496) sampling banner UV (0.5, 0.125) + c0 */
        dw8_vk_set_texture(0u, kSynRt);
        dw8_vk_set_sampler_state(0u, 5u, 1u);
        dw8_vk_set_sampler_state(0u, 6u, 1u);
        dw8_vk_set_shader(kPsTexAddC0, 1);
        set_ps_c0(0.0f, 30.0f / 255.0f, 80.0f / 255.0f, 0.0f);
        draw_quad_ndc(px_to_ndc_x(208), px_to_ndc_y(496), px_to_ndc_x(304), px_to_ndc_y(432),
                      0.5f, 0.5f, 0.125f, 0.5f, 0.125f);
        dw8_vk_set_texture(0u, 0u);
        dw8_vk_end_scene();

        std::vector<uint8_t> gpu_syn;
        CHECK_M26B(readback_rt_id_rgba8(kSynRt, gpu_syn), "readback 512x512 synthetic multi-feature scene");

        /* Exact CPU Software Reference Rasterizer */
        std::vector<uint8_t> cpu_syn(kSynW * kSynH * 4u, 0u);
        auto set_cpu_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t bl) {
            size_t o = (static_cast<size_t>(y) * kSynW + x) * 4u;
            cpu_syn[o + 0] = r; cpu_syn[o + 1] = g; cpu_syn[o + 2] = bl; cpu_syn[o + 3] = 255u;
        };
        for (uint32_t y = 0; y < kSynH; ++y) {
            for (uint32_t x = 0; x < kSynW; ++x) {
                if (x < 256u) set_cpu_px(x, y, 36u, 68u, 124u);
                else          set_cpu_px(x, y, 116u, 52u, 44u);
                if (x >= 96u && x < 416u && y >= 32u && y < 96u) {
                    set_cpu_px(x, y, 232u, 188u, 64u);
                }
                if (x >= 64u && x < 192u && y >= 144u && y < 336u) {
                    set_cpu_px(x, y, 80u, 220u, 160u);
                } else if (x >= 320u && x < 448u && y >= 144u && y < 336u) {
                    set_cpu_px(x, y, 220u, 120u, 240u);
                }
                if (x >= 128u && x < 384u && y >= 240u && y < 420u) {
                    size_t o = (static_cast<size_t>(y) * kSynW + x) * 4u;
                    const double bf[3] = {96.0 / 255.0, 160.0 / 255.0, 192.0 / 255.0};
                    const double sc[3] = {240.0, 200.0, 100.0};
                    for (int c = 0; c < 3; ++c) {
                        double v = sc[c] * bf[c] + static_cast<double>(cpu_syn[o + c]) * (1.0 - bf[c]);
                        cpu_syn[o + c] = static_cast<uint8_t>(std::min(255.0, std::max(0.0, std::round(v))));
                    }
                }
                if (x >= 208u && x < 304u && y >= 432u && y < 496u) {
                    /* Banner color (232, 188, 64) + (0, 30, 80) clamped = (232, 218, 144) */
                    set_cpu_px(x, y, 232u, 218u, 144u);
                }
            }
        }

        synthetic_psnr_db = compute_rgb_psnr(gpu_syn.data(), cpu_syn.data(), static_cast<size_t>(kSynW) * kSynH, 4);
        std::printf("  [PSNR Synthetic] Lavapipe vs CPU software reference = %.2f dB (gate >= 35.0 dB)\n",
                    synthetic_psnr_db);
        CHECK_M26B(synthetic_psnr_db >= 35.0, "Offline synthetic scene PSNR >= 35.0 dB");
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_release_resource(kSynRt);
        dw8_vk_release_resource(kSynDs);
    }

    /* ========================================================================
     * 12. PSNR Check B: Static build/host_pc/dxvk_ref_3040x1904.ppm Regression
     * ======================================================================== */
    double dxvk_ref_psnr_db = 0.0;
    {
        const char *cands[] = {
            ref_ppm_override,
            "build/host_pc/dxvk_ref_3040x1904.ppm",
            "../build/host_pc/dxvk_ref_3040x1904.ppm",
        };
        uint32_t rw = 0u, rh = 0u;
        std::vector<uint8_t> ref_rgb;
        const char *loaded_path = nullptr;
        for (const char *cp : cands) {
            if (cp && cp[0] && load_ppm_p6(cp, rw, rh, ref_rgb)) {
                loaded_path = cp;
                break;
            }
        }
        CHECK_M26B(loaded_path != nullptr && rw == 3040u && rh == 1904u,
                   "loaded static build/host_pc/dxvk_ref_3040x1904.ppm (3040x1904)");

        std::vector<uint8_t> bgra(static_cast<size_t>(rw) * rh * 4u);
        const size_t px_cnt = static_cast<size_t>(rw) * rh;
        for (size_t i = 0; i < px_cnt; ++i) {
            bgra[i * 4 + 0] = ref_rgb[i * 3 + 2];
            bgra[i * 4 + 1] = ref_rgb[i * 3 + 1];
            bgra[i * 4 + 2] = ref_rgb[i * 3 + 0];
            bgra[i * 4 + 3] = 255u;
        }

        constexpr uint32_t kRefTex = 0x726B0050u;
        CHECK_M26B(dw8_vk_create_texture(kRefTex, rw, rh, 1u, 0u, 21u, 0u) == 1 &&
                   dw8_vk_upload_texture_level(kRefTex, 0u, bgra.data(), rw * 4u, rw, rh, 21u) == 1,
                   "upload dxvk_ref_3040x1904.ppm into vk_adreno texture");

        /* Exercise full scene_rt -> resolve_scene_to_composite -> 256x3 Gamma LUT pass */
        uint16_t d3d_shl8_ident[3][256];
        uint16_t near_ident[3][256];
        for (uint32_t ch = 0; ch < 3u; ++ch) {
            for (uint32_t i = 0; i < 256u; ++i) {
                d3d_shl8_ident[ch][i] = static_cast<uint16_t>(i << 8);
                near_ident[ch][i] = static_cast<uint16_t>(i * 257u);
            }
        }
        dw8_vk_set_gamma_ramp(0u, &d3d_shl8_ident[0][0]);
        CHECK_M26B(b.gamma_is_identity == 1, "canonical D3D9 (i << 8) ramp recognized as identity bypass");
        near_ident[0][255] = 65000u; /* >1 LSB perturbation forces full 256x3 LUT GPU pass */
        dw8_vk_set_gamma_ramp(0u, &near_ident[0][0]);
        CHECK_M26B(b.gamma_is_identity == 0, "perturbed ramp exercises full 256x3 Gamma LUT pass");

        dw8_vk_set_drs_level(0, 1);
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_set_viewport(0u, 0u, rw, rh, 0.0f, 1.0f);
        dw8_vk_set_vertex_decl(kVdeclPosUv);
        dw8_vk_set_shader(kVsPosUv, 0);
        dw8_vk_set_shader(kPsTexCopy, 1);
        dw8_vk_set_texture(0u, kRefTex);
        dw8_vk_set_sampler_state(0u, 5u, 2u /* LINEAR */);
        dw8_vk_set_sampler_state(0u, 6u, 2u /* LINEAR */);
        dw8_vk_set_render_state(7u, 0u);
        dw8_vk_set_render_state(14u, 0u);
        dw8_vk_set_render_state(27u, 0u);

        dw8_vk_begin_scene();
        dw8_vk_clear(0u, nullptr, 1u, 0xFF000000u, 1.0f, 0u);
        draw_quad_ndc(-1.0f, -1.0f, 1.0f, 1.0f);
        dw8_vk_end_scene();
        CHECK_M26B(dw8_vk_present_frame(0u, 0u, 4u) == 1, "present_frame on dxvk_ref_3040x1904");

        std::vector<uint8_t> out_rgba;
        CHECK_M26B(readback_tex_obj_rgba8(b.gamma_out_rt, out_rgba), "readback 3040x1904 presented frame");
        dxvk_ref_psnr_db = compute_rgb_psnr(out_rgba.data(), ref_rgb.data(), px_cnt, 3);
        std::printf("  [PSNR dxvk_ref] %s (3040x1904) = %.2f dB (gate >= 35.0 dB)\n",
                    loaded_path, dxvk_ref_psnr_db);
        CHECK_M26B(dxvk_ref_psnr_db >= 35.0, "Static dxvk_ref_3040x1904.ppm PSNR >= 35.0 dB");

        dw8_vk_set_texture(0u, 0u);
        dw8_vk_release_resource(kRefTex);
        dw8_vk_set_gamma_ramp(0u, nullptr);
    }

    /* Stage 1a: Pure FP32 default, P1-4 trimmed PS module cache & uploaded_mip_mask view clamp */
    {
        CHECK_M26B(dw8::vk::make_runtime_spv_options(false).disable_fp16 == 1,
                   "Stage 1a pure FP32 default (disable_fp16 == 1)");

        /* P1-4: position-only VS paired with PS reading texcoord0 -> trimmed PS cached */
        constexpr uint32_t kVsPosOnly = 0x726B0101u;
        constexpr uint32_t kPsNeedsUv = 0x726B0102u;
        const uint32_t vs_pos_only[] = {
            0xFFFE0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(1, 0),          /* dcl_position v0 */
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(6, 0),          /* dcl_position o0 */
            d3d_op(0x0001, 2), d3d_dst(6, 0), d3d_src(1, 0),                /* mov o0, v0 */
            0x0000FFFFu
        };
        const uint32_t ps_needs_uv[] = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),          /* dcl_texcoord0 v0 */
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(1, 0),                /* mov oC0, v0 */
            0x0000FFFFu
        };
        CHECK_M26B(dw8_vk_create_shader(kVsPosOnly, vs_pos_only, static_cast<uint32_t>(sizeof(vs_pos_only) / 4u), 0) == 1 &&
                   dw8_vk_create_shader(kPsNeedsUv, ps_needs_uv, static_cast<uint32_t>(sizeof(ps_needs_uv) / 4u), 1) == 1,
                   "create Stage 1a P1-4 VS/PS");
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(0u);
        dw8_vk_set_vertex_decl(kVdeclPosUv);
        dw8_vk_set_shader(kVsPosOnly, 0);
        dw8_vk_set_shader(kPsNeedsUv, 1);
        dw8_vk_begin_scene();
        draw_quad_ndc(-0.5f, -0.5f, 0.5f, 0.5f);
        dw8_vk_end_scene();
        auto pit = b.shaders.find(kPsNeedsUv);
        CHECK_M26B(pit != b.shaders.end() && !pit->second.trimmed_ps_modules.empty(),
                   "P1-4 lazily compiled and cached trimmed PS module");
        dw8_vk_set_shader(0u, 0);
        dw8_vk_set_shader(0u, 1);
        dw8_vk_release_resource(kVsPosOnly);
        dw8_vk_release_resource(kPsNeedsUv);

        /* Mip view clamp: A8 (1B/px, no box-filter seeding) 8x8 with 3 levels */
        constexpr uint32_t kMipTex = 0x726B0103u;
        CHECK_M26B(dw8_vk_create_texture(kMipTex, 8u, 8u, 3u, 0u, 28u /* D3DFMT_A8 */, 0u) == 1,
                   "create 8x8x3 D3DFMT_A8 texture for mip clamp test");
        std::vector<uint8_t> m0(8 * 8, 0x80u), m1(4 * 4, 0xA0u), m2(2 * 2, 0xC0u);
        auto mit = b.textures.find(kMipTex);
        CHECK_M26B(mit != b.textures.end() && mit->second.active_view_levels == 1u,
                   "initial mip view clamped to 1 before upload");
        CHECK_M26B(dw8_vk_upload_texture_level(kMipTex, 0u, m0.data(), 8u, 8u, 8u, 28u) == 1, "upload mip 0");
        CHECK_M26B(b.textures[kMipTex].active_view_levels == 1u, "mip view stays 1 after level 0 only");
        CHECK_M26B(dw8_vk_upload_texture_level(kMipTex, 2u, m2.data(), 2u, 2u, 2u, 28u) == 1, "upload mip 2 (gap)");
        CHECK_M26B(b.textures[kMipTex].active_view_levels == 1u, "mip view stays 1 with gap at level 1");
        CHECK_M26B(dw8_vk_upload_texture_level(kMipTex, 1u, m1.data(), 4u, 4u, 4u, 28u) == 1, "upload mip 1");
        CHECK_M26B(b.textures[kMipTex].active_view_levels == 3u, "mip view expands to 3 once contiguous");
        dw8_vk_release_resource(kMipTex);
        std::printf("  [Stage 1a] pure_fp32_default=1 p14_trimmed_ps=OK mip_view_clamp=1->1->1->3\n");
    }

    const uint64_t vuids = dw8_vk_get_vuid_count();
    dw8_vk_telemetry_t tel{};
    dw8_vk_get_frame_telemetry(&tel);
    std::printf("  [VVL & Sim] sizeof(PsoKey)=%zu magic=0x%08X gamma_fp16=%u vuid_errors=%llu sim_violations=%llu\n",
                sizeof(dw8::vk::PsoKey), dw8::vk::kPrewarmMagicDw8Vk, gamma_fp16_cnt,
                static_cast<unsigned long long>(vuids),
                static_cast<unsigned long long>(tel.sim_violations));
    CHECK_M26B(vuids == 0ULL, "Khronos VVL VUID == 0");
    CHECK_M26B(tel.sim_violations == 0ULL, "Zero Vulkan guard violations");
    CHECK_M26B(dw8_d3d9_get_glyph_tagged_count() == 0u, "Frozen 32B COM header zero glyph collisions");
    CHECK_M26B(cpu.esp == esp0, "Exact guest ESP balance preserved");

    if (json_out && json_out[0]) {
        FILE *jf = std::fopen(json_out, "wb");
        if (jf) {
            std::fprintf(jf,
                         "{\n"
                         "  \"status\": \"PASS\",\n"
                         "  \"sizeof_pso_key\": %zu,\n"
                         "  \"prewarm_magic_hex\": \"0x%08X\",\n"
                         "  \"gamma_spv_fp16_types\": %u,\n"
                         "  \"stateblock_rounds\": %u,\n"
                         "  \"stateblock_mismatches\": %u,\n"
                         "  \"split_screen_2p_clear_isolated\": true,\n"
                         "  \"two_sided_stencil_d8v2_64b\": true,\n"
                         "  \"post_cas_gamma_lut_256x3\": true,\n"
                         "  \"lazy_color_rt_snapshot\": true,\n"
                         "  \"depth_bias_d16_d24_d32f\": true,\n"
                         "  \"ctab_set_int_array_asan_guard\": true,\n"
                         "  \"synthetic_psnr_db\": %.2f,\n"
                         "  \"dxvk_ref_psnr_db\": %.2f,\n"
                         "  \"vuid_errors\": %llu,\n"
                         "  \"sim_violations\": %llu\n"
                         "}\n",
                         sizeof(dw8::vk::PsoKey),
                         dw8::vk::kPrewarmMagicDw8Vk,
                         gamma_fp16_cnt,
                         kSbRounds,
                         sb_mismatches,
                         synthetic_psnr_db,
                         dxvk_ref_psnr_db,
                         static_cast<unsigned long long>(vuids),
                         static_cast<unsigned long long>(tel.sim_violations));
            std::fclose(jf);
        }
    }

    dw8_d3d9_shutdown();
    dw8_vk_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

    std::printf("=== ALL M2.6b TESTS PASSED ===\n");
    return 0;
}
