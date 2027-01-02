#include "vk_adreno_internal.h"
#include "vk_pso_prewarm.h"
#include "vk_pass_bisector.h"
#include "../core/dw8_abi.h"
#include "sm3_ir.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#if defined(__linux__) && defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include <map>
#include <sys/mman.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#endif

extern "C" {
__attribute__((weak)) extern uint8_t *g_dw8_mem_base;
__attribute__((weak)) int dw8_mem_is_committed(uint32_t va, uint32_t size);
}

typedef struct dw8_window_lease {
    void    *win;
    uint32_t generation;
    int      valid;
} dw8_window_lease_t;

typedef struct dw8_hitch_event {
    uint64_t ts_ns;
    uint32_t frame;
    float    dt_ms;
    uint32_t world_va;
    uint32_t col_va;
    uint32_t fdraws;
    uint32_t pso_misses_delta;
    uint32_t vfs_bytes_delta;
    int32_t  drs_level;
    int32_t  gpu_temp_mc;
    int32_t  bat_temp_mc;
    uint8_t  telemetry_source;
    uint8_t  pad[3];
} dw8_hitch_event_t;

extern "C" {
__attribute__((weak)) int  dw8_android_begin_present(void);
__attribute__((weak)) void dw8_android_end_present(void);
__attribute__((weak)) int  dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease);
__attribute__((weak)) void dw8_android_release_window_after_present(dw8_window_lease_t *lease);
__attribute__((weak)) int  dw8_android_is_surface_gen_stale(uint32_t gen);
__attribute__((weak)) uint32_t dw8_android_get_active_bound_gen(void);
__attribute__((weak)) void dw8_sched_on_frame_end_v2(uint64_t wall_work_ns, uint64_t cpu_work_ns,
                                                     uint64_t gpu_work_ns, int target_fps);
__attribute__((weak)) void dw8_sched_get_frame_metrics(double *out_fps, double *out_p99_ms,
                                                       uint64_t *out_frames);
__attribute__((weak)) void dw8_watchdog_heartbeat(int thread_slot);
__attribute__((weak)) void dw8_watchdog_set_exempt(uint32_t mask, int enable);
__attribute__((weak)) void dw8_crash_record_gfx_op(uint32_t op_tag, uint32_t arg0, uint32_t arg1);
__attribute__((weak)) void dw8_hitch_record(const dw8_hitch_event_t *ev);
}

namespace dw8::vk {

namespace {

struct WindowLeaseGuard {
    dw8_window_lease_t lease{};
    bool active = false;
    bool acquired = false;
    WindowLeaseGuard() {
        if (dw8_android_acquire_window_for_present) {
            active = true;
            acquired = (dw8_android_acquire_window_for_present(&lease) != 0) && (lease.valid != 0);
        }
    }
    ~WindowLeaseGuard() {
        if (acquired && dw8_android_release_window_after_present) {
            dw8_android_release_window_after_present(&lease);
        }
    }
    WindowLeaseGuard(const WindowLeaseGuard &) = delete;
    WindowLeaseGuard &operator=(const WindowLeaseGuard &) = delete;
};

constexpr uint64_t kFenceTimeoutNs = 2000000000ULL; /* 2.0s bounded wait */

/* D3D9 SetStreamSourceFreq state (D3DSTREAMSOURCE_INDEXEDDATA=0x40000000, D3DSTREAMSOURCE_INSTANCEDATA=0x80000000) */
uint32_t g_vk_stream_freq[16] = {
    1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
    1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u
};

uint64_t monotonic_now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t fnv1a_bytes(const void *data, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint32_t d3d_prim_vertex_count(uint32_t prim_type, uint32_t prim_count) {
    switch (prim_type) {
    case 1: return prim_count;          /* POINTLIST */
    case 2: return prim_count * 2u;     /* LINELIST */
    case 3: return prim_count + 1u;     /* LINESTRIP */
    case 4: return prim_count * 3u;     /* TRIANGLELIST */
    case 5: return prim_count + 2u;     /* TRIANGLESTRIP */
    case 6: return prim_count + 2u;     /* TRIANGLEFAN */
    default: return prim_count * 3u;
    }
}

VkPrimitiveTopology d3d_to_vk_topology(uint32_t prim_type) {
    switch (prim_type) {
    case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

VkFormat decl_type_to_vk_format(uint8_t type) {
    switch (type) {
    case 0: return VK_FORMAT_R32_SFLOAT;          /* FLOAT1 */
    case 1: return VK_FORMAT_R32G32_SFLOAT;       /* FLOAT2 */
    case 2: return VK_FORMAT_R32G32B32_SFLOAT;    /* FLOAT3 */
    case 3: return VK_FORMAT_R32G32B32A32_SFLOAT; /* FLOAT4 */
    case 4: return VK_FORMAT_B8G8R8A8_UNORM;      /* D3DCOLOR */
    case 5: return VK_FORMAT_R8G8B8A8_UNORM;      /* UBYTE4 (scaled *255 in VS via vs_dec3n_attr_mask[16..31]) */
    case 6: return VK_FORMAT_R16G16_SSCALED;             /* SHORT2 */
    case 7: return VK_FORMAT_R16G16B16A16_SSCALED;       /* SHORT4 */
    case 8: return VK_FORMAT_R8G8B8A8_UNORM;             /* UBYTE4N */
    case 9: return VK_FORMAT_R16G16_SNORM;               /* SHORT2N */
    case 10: return VK_FORMAT_R16G16B16A16_SNORM;        /* SHORT4N */
    case 11: return VK_FORMAT_R16G16_UNORM;              /* USHORT2N */
    case 12: return VK_FORMAT_R16G16B16A16_UNORM;        /* USHORT4N */
    case 13: return VK_FORMAT_A2B10G10R10_USCALED_PACK32;/* UDEC3 */
    case 14: return VK_FORMAT_A2B10G10R10_SNORM_PACK32; /* DEC3N */
    case 15: return VK_FORMAT_R16G16_SFLOAT;      /* FLOAT16_2 */
    case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;/* FLOAT16_4 */
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

void build_fvf_elems(uint32_t fvf, std::vector<RawVertexElem> &out, uint32_t &out_stride) {
    out.clear();
    uint32_t off = 0;
    const uint32_t pos = fvf & 0x0Eu;
    if (pos == 0x04u) { /* D3DFVF_XYZRHW */
        out.push_back({0, static_cast<uint16_t>(off), 3 /* FLOAT4 */, 0, 9 /* POSITIONT */, 0});
        off += 16u;
    } else if (pos == 0x02u) { /* D3DFVF_XYZ */
        out.push_back({0, static_cast<uint16_t>(off), 2 /* FLOAT3 */, 0, 0 /* POSITION */, 0});
        off += 12u;
    } else if (pos >= 0x06u) {
        out.push_back({0, static_cast<uint16_t>(off), 2 /* FLOAT3 */, 0, 0 /* POSITION */, 0});
        off += 12u;
        uint32_t nb = (pos - 4u) / 2u;
        uint8_t beta_type = 0xFFu;
        if (fvf & 0x8000u /* D3DFVF_LASTBETA_D3DCOLOR */) beta_type = 4u;
        else if (fvf & 0x1000u /* D3DFVF_LASTBETA_UBYTE4 */) beta_type = 5u;
        else if (nb == 5u) beta_type = 0u;
        if (beta_type != 0xFFu && nb > 0u) nb--;
        if (nb > 0u) {
            uint8_t bw_type = static_cast<uint8_t>(std::min<uint32_t>(nb - 1u, 3u));
            out.push_back({0, static_cast<uint16_t>(off), bw_type, 0, 1 /* BLENDWEIGHT */, 0});
            off += nb * 4u;
        }
        if (beta_type != 0xFFu) {
            out.push_back({0, static_cast<uint16_t>(off), beta_type, 0, 2 /* BLENDINDICES */, 0});
            off += 4u;
        }
    }
    if (fvf & 0x10u) { /* D3DFVF_NORMAL */
        out.push_back({0, static_cast<uint16_t>(off), 2 /* FLOAT3 */, 0, 3 /* NORMAL */, 0});
        off += 12u;
    }
    if (fvf & 0x20u) { /* D3DFVF_PSIZE */
        out.push_back({0, static_cast<uint16_t>(off), 0 /* FLOAT1 */, 0, 4 /* PSIZE */, 0});
        off += 4u;
    }
    if (fvf & 0x40u) { /* D3DFVF_DIFFUSE */
        out.push_back({0, static_cast<uint16_t>(off), 4 /* D3DCOLOR */, 0, 10 /* COLOR */, 0});
        off += 4u;
    }
    if (fvf & 0x80u) { /* D3DFVF_SPECULAR */
        out.push_back({0, static_cast<uint16_t>(off), 4 /* D3DCOLOR */, 0, 10 /* COLOR */, 1});
        off += 4u;
    }
    const uint32_t tc_cnt = (fvf >> 8) & 0xFu;
    for (uint32_t t = 0; t < tc_cnt; ++t) {
        const uint32_t sc = (fvf >> (16u + t * 2u)) & 3u;
        uint8_t dtype = 1; /* FLOAT2 */
        uint32_t bytes = 8u;
        if (sc == 1u) { dtype = 2; bytes = 12u; }
        else if (sc == 2u) { dtype = 3; bytes = 16u; }
        else if (sc == 3u) { dtype = 0; bytes = 4u; }
        out.push_back({0, static_cast<uint16_t>(off), dtype, 0, 5 /* TEXCOORD */, static_cast<uint8_t>(t)});
        off += bytes;
    }
    out_stride = off;
}

VkCompareOp d3d_cmp_to_vk(uint32_t cmp) {
    switch (cmp) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case 8: return VK_COMPARE_OP_ALWAYS;
    default: return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}

VkBlendFactor d3d_blend_to_vk(uint32_t b) {
    switch (b) {
    case 1:  return VK_BLEND_FACTOR_ZERO;
    case 2:  return VK_BLEND_FACTOR_ONE;
    case 3:  return VK_BLEND_FACTOR_SRC_COLOR;
    case 4:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5:  return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7:  return VK_BLEND_FACTOR_DST_ALPHA;
    case 8:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9:  return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 12: return VK_BLEND_FACTOR_SRC_ALPHA;           /* D3DBLEND_BOTHSRCALPHA */
    case 13: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; /* D3DBLEND_BOTHINVSRCALPHA */
    case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static inline void resolve_d3d_both_blend_pair(uint32_t &src_f, uint32_t &dst_f) {
    if (src_f == 12u /* D3DBLEND_BOTHSRCALPHA */) {
        src_f = 5u; /* SRCALPHA */
        dst_f = 6u; /* INVSRCALPHA */
    } else if (src_f == 13u /* D3DBLEND_BOTHINVSRCALPHA */) {
        src_f = 6u; /* INVSRCALPHA */
        dst_f = 5u; /* SRCALPHA */
    }
}

VkBlendOp d3d_blendop_to_vk(uint32_t op) {
    switch (op) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

VkSamplerAddressMode d3d_addr_to_vk(uint32_t a) {
    switch (a) {
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static int ops_env_truthy(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0] || std::strcmp(v, "0") == 0) return 0;
    return 1;
}

static float ops_env_float(const char *name, float def_val) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return def_val;
    char *endp = nullptr;
    float parsed = std::strtof(v, &endp);
    if (endp == v || !std::isfinite(parsed)) return def_val;
    return parsed;
}

static bool ops_env_default_on(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return true;
    if (std::strcmp(v, "0") == 0 ||
        std::strcmp(v, "false") == 0 || std::strcmp(v, "FALSE") == 0 ||
        std::strcmp(v, "off") == 0   || std::strcmp(v, "OFF") == 0 ||
        std::strcmp(v, "no") == 0    || std::strcmp(v, "NO") == 0) {
        return false;
    }
    return true;
}

static inline int map_d3d_sampler_stage(uint32_t stage) {
    if (stage < 16u) return static_cast<int>(stage);
    if (stage >= 257u && stage <= 260u) return static_cast<int>(16u + (stage - 257u));
    if (stage >= 16u && stage < kMaxSamplers) return static_cast<int>(stage);
    return -1;
}

static void mark_color_rt_dirty_rect(TextureObj &rt, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (rt.is_depth || rt.width == 0u || rt.height == 0u) return;
    const int32_t mw = static_cast<int32_t>(rt.width);
    const int32_t mh = static_cast<int32_t>(rt.height);
    x0 = std::max<int32_t>(0, std::min<int32_t>(x0, mw));
    y0 = std::max<int32_t>(0, std::min<int32_t>(y0, mh));
    x1 = std::max<int32_t>(x0, std::min<int32_t>(x1, mw));
    y1 = std::max<int32_t>(y0, std::min<int32_t>(y1, mh));
    if (x1 <= x0 || y1 <= y0) return;
    if (!rt.color_copy_dirty || rt.color_dirty_x1 <= rt.color_dirty_x0 || rt.color_dirty_y1 <= rt.color_dirty_y0) {
        rt.color_dirty_x0 = x0;
        rt.color_dirty_y0 = y0;
        rt.color_dirty_x1 = x1;
        rt.color_dirty_y1 = y1;
    } else {
        rt.color_dirty_x0 = std::min(rt.color_dirty_x0, x0);
        rt.color_dirty_y0 = std::min(rt.color_dirty_y0, y0);
        rt.color_dirty_x1 = std::max(rt.color_dirty_x1, x1);
        rt.color_dirty_y1 = std::max(rt.color_dirty_y1, y1);
    }
    rt.color_copy_dirty = 1u;
    rt.rb_dirty_in_open_cmd = 1u;
}

static float get_cas_sharpness() {
    if (ops_env_truthy("DW8_FORCE_ORIG")) return 0.0f;
    const char *env_s = std::getenv("DW8_VK_CAS_SHARPNESS");
    if (env_s && env_s[0]) {
        char *endp = nullptr;
        float val = std::strtof(env_s, &endp);
        if (endp != env_s && std::isfinite(val)) {
            return std::max(0.0f, std::min(1.0f, val));
        }
    }
    return 0.0f;
}

static float get_spatial_cr_cas_sharpness() {
    if (ops_env_truthy("DW8_FORCE_ORIG")) return 0.0f;
    const char *env_s = std::getenv("DW8_VK_SPATIAL_SHARPNESS");
    if (env_s && env_s[0]) {
        char *endp = nullptr;
        float val = std::strtof(env_s, &endp);
        if (endp != env_s && std::isfinite(val)) {
            return std::max(0.0f, std::min(1.0f, val));
        }
    }
    return 0.0f;
}

static float get_mip_lod_bias_offset() {
    if (ops_env_truthy("DW8_FORCE_ORIG")) return 0.0f;
    const char *env_b = std::getenv("DW8_VK_MIP_LOD_BIAS");
    if (env_b && env_b[0]) {
        char *endp = nullptr;
        float val = std::strtof(env_b, &endp);
        if (endp != env_b && std::isfinite(val)) {
            return val;
        }
    }
    return 0.0f;
}

VkSampler get_or_create_sampler(AdrenoBackend &b, uint32_t stage) {
    if (stage >= kMaxSamplers) return b.default_sampler;
    const uint32_t au  = b.sampler_states[stage][1] ? b.sampler_states[stage][1] : 1u;
    const uint32_t av  = b.sampler_states[stage][2] ? b.sampler_states[stage][2] : 1u;
    const uint32_t aw  = b.sampler_states[stage][3] ? b.sampler_states[stage][3] : 1u;
    const uint32_t mag = b.sampler_states[stage][5] ? b.sampler_states[stage][5] : 1u;
    const uint32_t min = b.sampler_states[stage][6] ? b.sampler_states[stage][6] : 1u;
    const uint32_t mip = b.sampler_states[stage][7];
    uint32_t max_aniso_raw = b.sampler_states[stage][10]; /* D3DSAMP_MAXANISOTROPY */
    const uint32_t lod_bias_bits = b.sampler_states[stage][8];  /* D3DSAMP_MIPMAPLODBIAS */
    const float max_lod = (mip == 0u) ? 0.0f : 12.0f;
    const bool is_3d_mipmapped = (max_lod > 0.5f) && !rhi_cbs().is_ui_pass();
    const bool oracle_1200p = (ops_env_truthy("DW8_DXVK_ORACLE_1200P") != 0);
    const bool force_orig = (ops_env_truthy("DW8_FORCE_ORIG") != 0) || oracle_1200p;

    float lod_bias = 0.0f;
    std::memcpy(&lod_bias, &lod_bias_bits, sizeof(float));
    if (!std::isfinite(lod_bias)) lod_bias = 0.0f;
    if (is_3d_mipmapped) {
        if (!force_orig) {
            lod_bias += get_mip_lod_bias_offset();
        } else if (oracle_1200p && std::getenv("DW8_VK_MIP_LOD_BIAS")) {
            lod_bias += get_mip_lod_bias_offset();
        }
    }
    const float max_hw_bias = (b.phys_props.limits.maxSamplerLodBias > 0.0f)
                                  ? std::min(2.0f, b.phys_props.limits.maxSamplerLodBias)
                                  : 2.0f;
    lod_bias = std::max(-max_hw_bias, std::min(max_hw_bias, lod_bias));
    const int32_t bias_q = static_cast<int32_t>(std::lround(lod_bias * 16.0f)); /* [-32..32] */

    const bool force_aniso_opt = (ops_env_truthy("DW8_VK_FORCE_ANISO") != 0);
    const bool want_aniso = !oracle_1200p &&
                            (mag == 3u || min == 3u || (mip != 0u && max_aniso_raw > 1u) ||
                             (force_aniso_opt && !force_orig && is_3d_mipmapped && (mag >= 2u || min >= 2u)));
    const float hw_max_aniso = std::max(1.0f, std::min(16.0f, b.phys_props.limits.maxSamplerAnisotropy));
    bool force_nearest = false;
    if (b.bound_tex[stage] != 0u && (mag >= 2u || min >= 2u || mip >= 2u || want_aniso)) {
        auto tit = b.textures.find(b.bound_tex[stage]);
        if (tit != b.textures.end() && tit->second.vk_fmt != VK_FORMAT_UNDEFINED &&
            b.vk.pfn_vkGetPhysicalDeviceFormatProperties) {
            VkFormatProperties fp{};
            b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, tit->second.vk_fmt, &fp);
            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0u) {
                force_nearest = true;
            }
        }
    }

    const uint32_t eff_aniso = (!force_nearest && want_aniso)
                                   ? std::min<uint32_t>(
                                         static_cast<uint32_t>(hw_max_aniso),
                                         (max_aniso_raw > 1u) ? max_aniso_raw : 16u)
                                   : 1u;
    const uint64_t key = (static_cast<uint64_t>(au & 7u)) |
                         (static_cast<uint64_t>(av & 7u) << 3) |
                         (static_cast<uint64_t>(aw & 7u) << 6) |
                         (static_cast<uint64_t>(mag & 7u) << 9) |
                         (static_cast<uint64_t>(min & 7u) << 12) |
                         (static_cast<uint64_t>(mip & 7u) << 15) |
                         (static_cast<uint64_t>(eff_aniso & 0x1Fu) << 18) |
                         (static_cast<uint64_t>(static_cast<uint32_t>(bias_q + 64) & 0xFFu) << 24) |
                         (force_nearest ? (1ULL << 32) : 0ULL);
    auto it = b.sampler_cache.find(key);
    if (it != b.sampler_cache.end()) return it->second;

    VkFilter mag_vk = (!force_nearest && mag >= 2u) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkFilter min_vk = (!force_nearest && min >= 2u) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = mag_vk;
    sci.minFilter = min_vk;
    sci.mipmapMode = (!force_nearest && mip >= 2u) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = d3d_addr_to_vk(au);
    sci.addressModeV = d3d_addr_to_vk(av);
    sci.addressModeW = d3d_addr_to_vk(aw);
    sci.mipLodBias = lod_bias;
    sci.anisotropyEnable = (eff_aniso > 1u && b.phys_props.limits.maxSamplerAnisotropy > 1.0f) ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy = sci.anisotropyEnable ? static_cast<float>(eff_aniso) : 1.0f;
    sci.maxLod = max_lod;
    VkSampler samp = VK_NULL_HANDLE;
    if (b.vk.pfn_vkCreateSampler(b.device, &sci, nullptr, &samp) == VK_SUCCESS && samp != VK_NULL_HANDLE) {
        b.sampler_cache[key] = samp;
        return samp;
    }
    return b.default_sampler;
}

uint32_t compute_ffp_ps_flags(const AdrenoBackend &b) {
    /* bit0: rgb arg only; bit1: rgb tex only; bit2: alpha arg only; bit3: alpha tex only;
     * bit4: rgb arg is TFACTOR; bit5: alpha arg is TFACTOR */
    uint32_t flags = 0u;
    const uint32_t cop  = b.tss_states[0][1] ? b.tss_states[0][1] : 4u; /* D3DTOP_MODULATE */
    const uint32_t ca1  = b.tss_states[0][2]; /* D3DTA_DIFFUSE=0, TEXTURE=2, TFACTOR=3 */
    const uint32_t ca2  = b.tss_states[0][3];
    const uint32_t aop  = b.tss_states[0][4] ? b.tss_states[0][4] : 2u; /* D3DTOP_SELECTARG1 */
    const uint32_t aa1  = b.tss_states[0][5];
    const uint32_t aa2  = b.tss_states[0][6];
    const bool has_tex  = (b.bound_tex[0] != 0u);

    auto is_color_arg = [](uint32_t a) { return a == 0u || a == 3u; }; /* DIFFUSE or TFACTOR */
    if (!has_tex || cop == 1u /* DISABLE */) {
        flags |= 1u;
        if (ca2 == 3u || ca1 == 3u) flags |= 16u;
    } else if (cop == 2u /* SELECTARG1 */) {
        if (ca1 == 2u /* TEXTURE */) flags |= 2u;
        else if (is_color_arg(ca1)) { flags |= 1u; if (ca1 == 3u) flags |= 16u; }
    } else if (cop == 3u /* SELECTARG2 */) {
        if (ca2 == 2u /* TEXTURE */) flags |= 2u;
        else if (is_color_arg(ca2)) { flags |= 1u; if (ca2 == 3u) flags |= 16u; }
    } else {
        if (ca1 == 3u || ca2 == 3u) flags |= 16u;
    }

    if (!has_tex || aop == 1u /* DISABLE */) {
        flags |= 4u;
        if (aa2 == 3u || aa1 == 3u) flags |= 32u;
    } else if (aop == 2u /* SELECTARG1 */) {
        if (aa1 == 2u /* TEXTURE */) flags |= 8u;
        else if (is_color_arg(aa1)) { flags |= 4u; if (aa1 == 3u) flags |= 32u; }
    } else if (aop == 3u /* SELECTARG2 */) {
        if (aa2 == 2u /* TEXTURE */) flags |= 8u;
        else if (is_color_arg(aa2)) { flags |= 4u; if (aa2 == 3u) flags |= 32u; }
    } else {
        if (aa1 == 3u || aa2 == 3u) flags |= 32u;
    }
    return flags;
}

static VkStencilOp d3d_stencilop_to_vk(uint32_t op) {
    switch (op) {
    case 1: return VK_STENCIL_OP_KEEP;
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static bool is_fp32_vk_format(VkFormat fmt) {
    return fmt == VK_FORMAT_R32_SFLOAT ||
           fmt == VK_FORMAT_R32G32_SFLOAT ||
           fmt == VK_FORMAT_R32G32B32A32_SFLOAT;
}

#if defined(__linux__) && defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
struct SoakMmapSlice {
    void  *ptr = nullptr;
    size_t map_len = 0u;
};
static std::atomic<int> g_combat_soak_mmap_shadows{0};
static std::map<uint64_t, SoakMmapSlice> g_combat_soak_tex_mmaps;
static size_t g_combat_soak_tex_mmap_bytes = 0u;

static void dw8_combat_store_tex_mmap_shadow(uint32_t tex_id, uint32_t level, uint32_t layer,
                                             const uint8_t *data, uint32_t total_bytes) {
    const uint64_t key = (static_cast<uint64_t>(tex_id) << 16) |
                         (static_cast<uint64_t>(layer & 0xFFu) << 8) |
                         static_cast<uint64_t>(level & 0xFFu);
    const size_t map_len = (static_cast<size_t>(total_bytes) + 4095u) & ~static_cast<size_t>(4095u);
    auto it = g_combat_soak_tex_mmaps.find(key);
    if (it != g_combat_soak_tex_mmaps.end()) {
        if (it->second.ptr && it->second.map_len == map_len) {
            std::memcpy(it->second.ptr, data, total_bytes);
            return;
        }
        if (it->second.ptr && it->second.map_len > 0u) {
            (void)munmap(it->second.ptr, it->second.map_len);
            if (g_combat_soak_tex_mmap_bytes >= it->second.map_len) {
                g_combat_soak_tex_mmap_bytes -= it->second.map_len;
            }
        }
        g_combat_soak_tex_mmaps.erase(it);
    }
    void *p = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && p != nullptr) {
        std::memcpy(p, data, total_bytes);
        g_combat_soak_tex_mmaps[key] = SoakMmapSlice{p, map_len};
        g_combat_soak_tex_mmap_bytes += map_len;
    }
}

static void dw8_combat_free_tex_mmap_shadows(uint32_t tex_id) {
    if (tex_id == 0u || g_combat_soak_tex_mmaps.empty()) return;
    const uint64_t lo = static_cast<uint64_t>(tex_id) << 16;
    const uint64_t hi = (static_cast<uint64_t>(tex_id) + 1ULL) << 16;
    auto it = g_combat_soak_tex_mmaps.lower_bound(lo);
    while (it != g_combat_soak_tex_mmaps.end() && it->first < hi) {
        if (it->second.ptr && it->second.map_len > 0u) {
            (void)munmap(it->second.ptr, it->second.map_len);
            if (g_combat_soak_tex_mmap_bytes >= it->second.map_len) {
                g_combat_soak_tex_mmap_bytes -= it->second.map_len;
            }
        }
        it = g_combat_soak_tex_mmaps.erase(it);
    }
}
#endif

static void queue_deferred_destroy_tex(AdrenoBackend &b, TextureObj &t) {
#if defined(__linux__) && defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    dw8_combat_free_tex_mmap_shadows(t.id);
#endif
    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        b.frames[fi].cached_set1 = VK_NULL_HANDLE;
        b.frames[fi].cached_set2 = VK_NULL_HANDLE;
    }
    FrameSync &fs = b.frames[b.cur_frame];
    if (t.depth_copy_view != VK_NULL_HANDLE) fs.deferred_views.push_back(t.depth_copy_view);
    if (t.depth_copy_img != VK_NULL_HANDLE) fs.deferred_images.push_back(t.depth_copy_img);
    if (t.depth_copy_mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(t.depth_copy_mem);
    if (t.color_copy_view_srgb != VK_NULL_HANDLE) fs.deferred_views.push_back(t.color_copy_view_srgb);
    if (t.color_copy_view != VK_NULL_HANDLE) fs.deferred_views.push_back(t.color_copy_view);
    if (t.color_copy_img != VK_NULL_HANDLE) fs.deferred_images.push_back(t.color_copy_img);
    if (t.color_copy_mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(t.color_copy_mem);
    if (t.sample_view != VK_NULL_HANDLE) fs.deferred_views.push_back(t.sample_view);
    if (t.view_srgb != VK_NULL_HANDLE) fs.deferred_views.push_back(t.view_srgb);
    if (t.view != VK_NULL_HANDLE) fs.deferred_views.push_back(t.view);
    if (t.image != VK_NULL_HANDLE) fs.deferred_images.push_back(t.image);
    if (t.mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(t.mem);
    t.depth_copy_view = VK_NULL_HANDLE;
    t.depth_copy_img = VK_NULL_HANDLE;
    t.depth_copy_mem = VK_NULL_HANDLE;
    t.depth_copy_w = 0u;
    t.depth_copy_h = 0u;
    t.depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t.depth_copy_dirty = 1u;
    t.color_copy_view_srgb = VK_NULL_HANDLE;
    t.color_copy_view = VK_NULL_HANDLE;
    t.color_copy_img = VK_NULL_HANDLE;
    t.color_copy_mem = VK_NULL_HANDLE;
    t.color_copy_w = 0u;
    t.color_copy_h = 0u;
    t.color_dirty_x0 = 0;
    t.color_dirty_y0 = 0;
    t.color_dirty_x1 = 0;
    t.color_dirty_y1 = 0;
    t.color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t.color_copy_dirty = 1u;
    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        if (t.rb_ptr[fi] != nullptr && t.rb_mem[fi] != VK_NULL_HANDLE && b.vk.pfn_vkUnmapMemory) {
            b.vk.pfn_vkUnmapMemory(b.device, t.rb_mem[fi]);
        }
        t.rb_ptr[fi] = nullptr;
        if (t.rb_buf[fi] != VK_NULL_HANDLE) fs.deferred_buffers.push_back(t.rb_buf[fi]);
        if (t.rb_mem[fi] != VK_NULL_HANDLE) fs.deferred_mems.push_back(t.rb_mem[fi]);
        t.rb_buf[fi] = VK_NULL_HANDLE;
        t.rb_mem[fi] = VK_NULL_HANDLE;
        t.rb_slot_valid[fi] = 0u;
    }
    t.rb_cap = 0u;
    t.rb_auto_stage = 0u;
    t.rb_dirty_in_open_cmd = 0u;
    t.rb_latest_submitted_slot = -1;
    t.rb_latest_completed_slot = -1;
    t.sample_view = VK_NULL_HANDLE;
    t.view_srgb = VK_NULL_HANDLE;
    t.view = VK_NULL_HANDLE;
    t.image = VK_NULL_HANDLE;
    t.mem = VK_NULL_HANDLE;
}

static bool ensure_depth_snapshot_ready(AdrenoBackend &b, TextureObj &ds) {
    if (!ds.is_depth || ds.image == VK_NULL_HANDLE || ds.width == 0 || ds.height == 0) return false;
    if (ds.layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;

    if (ds.depth_copy_img != VK_NULL_HANDLE &&
        (ds.depth_copy_w != ds.width || ds.depth_copy_h != ds.height)) {
        FrameSync &fs = b.frames[b.cur_frame];
        if (ds.depth_copy_view != VK_NULL_HANDLE) fs.deferred_views.push_back(ds.depth_copy_view);
        if (ds.depth_copy_img != VK_NULL_HANDLE) fs.deferred_images.push_back(ds.depth_copy_img);
        if (ds.depth_copy_mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(ds.depth_copy_mem);
        ds.depth_copy_view = VK_NULL_HANDLE;
        ds.depth_copy_img = VK_NULL_HANDLE;
        ds.depth_copy_mem = VK_NULL_HANDLE;
        ds.depth_copy_w = 0u;
        ds.depth_copy_h = 0u;
        ds.depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        ds.depth_copy_dirty = 1u;
    }

    if (ds.depth_copy_img == VK_NULL_HANDLE) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = ds.vk_fmt;
        ici.extent = {ds.width, ds.height, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (b.vk.pfn_vkCreateImage(b.device, &ici, nullptr, &ds.depth_copy_img) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetImageMemoryRequirements(b.device, ds.depth_copy_img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type_exact(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.mem_type_dev_local);
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &ds.depth_copy_mem) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyImage(b.device, ds.depth_copy_img, nullptr);
            ds.depth_copy_img = VK_NULL_HANDLE;
            return false;
        }
        b.vk.pfn_vkBindImageMemory(b.device, ds.depth_copy_img, ds.depth_copy_mem, 0);

        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = ds.depth_copy_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = ds.vk_fmt;
        if (is_depth_texture_format(ds.d3d_fmt)) {
            ivci.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                               VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R};
        }
        ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &ds.depth_copy_view) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyImage(b.device, ds.depth_copy_img, nullptr);
            b.vk.pfn_vkFreeMemory(b.device, ds.depth_copy_mem, nullptr);
            ds.depth_copy_img = VK_NULL_HANDLE;
            ds.depth_copy_mem = VK_NULL_HANDLE;
            return false;
        }
        ds.depth_copy_w = ds.width;
        ds.depth_copy_h = ds.height;
        ds.depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        ds.depth_copy_dirty = 1;
    }

    if (!ds.depth_copy_dirty && ds.depth_copy_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        return true;
    }

    end_rendering_if_active(b);
    VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
    const VkImageLayout orig_ds_layout = ds.layout;
    const VkImageAspectFlags full_asp = vk_depth_aspect_for_format(ds.vk_fmt);

    transition_image_barrier(b, cmd, ds.image, full_asp, orig_ds_layout,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_image_barrier(b, cmd, ds.depth_copy_img, full_asp, ds.depth_copy_layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    if (b.enc_running.load(std::memory_order_acquire)) {
        EncCopyImagePayload cp{};
        cp.frame_idx = b.cur_frame;
        cp.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        cp.w = ds.width;
        cp.h = ds.height;
        cp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        cp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        cp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ds.image));
        cp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ds.depth_copy_img));
        enc_push_and_wake(b, ENC_OP_COPY_IMAGE, &cp, sizeof(cp));
    } else if (b.vk.pfn_vkCmdCopyImage) {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        region.extent = {ds.width, ds.height, 1};
        b.vk.pfn_vkCmdCopyImage(cmd, ds.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                ds.depth_copy_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                1, &region);
    }

    transition_image_barrier(b, cmd, ds.depth_copy_img, full_asp,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT);
    ds.depth_copy_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    transition_image_barrier(b, cmd, ds.image, full_asp,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                             VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                             VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    ds.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    ds.depth_copy_dirty = 0;
    return true;
}

static bool ensure_color_rt_snapshot_ready(AdrenoBackend &b, TextureObj &rt) {
    if (!ops_env_default_on("DW8_VK_RT_SNAPSHOT")) return false;
    if (rt.is_depth || rt.image == VK_NULL_HANDLE || rt.width == 0u || rt.height == 0u) return false;
    if (rt.layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;

    if (rt.color_copy_img != VK_NULL_HANDLE &&
        (rt.color_copy_w != rt.width || rt.color_copy_h != rt.height)) {
        FrameSync &fs = b.frames[b.cur_frame];
        if (rt.color_copy_view_srgb != VK_NULL_HANDLE) fs.deferred_views.push_back(rt.color_copy_view_srgb);
        if (rt.color_copy_view != VK_NULL_HANDLE) fs.deferred_views.push_back(rt.color_copy_view);
        if (rt.color_copy_img != VK_NULL_HANDLE) fs.deferred_images.push_back(rt.color_copy_img);
        if (rt.color_copy_mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(rt.color_copy_mem);
        rt.color_copy_view_srgb = VK_NULL_HANDLE;
        rt.color_copy_view = VK_NULL_HANDLE;
        rt.color_copy_img = VK_NULL_HANDLE;
        rt.color_copy_mem = VK_NULL_HANDLE;
        rt.color_copy_w = 0u;
        rt.color_copy_h = 0u;
        rt.color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        rt.color_copy_dirty = 1u;
    }

    if (rt.color_copy_img == VK_NULL_HANDLE) {
        const VkFormat srgb_fmt = srgb_counterpart_format(rt.vk_fmt);
        const bool want_srgb = (srgb_fmt != VK_FORMAT_UNDEFINED);
        VkFormat fmt_list[2] = {rt.vk_fmt, srgb_fmt};
        VkImageFormatListCreateInfo ifl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        if (want_srgb) {
            ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            if (ops_env_truthy("DW8_VK_ENABLE_IMAGE_FORMAT_LIST")) {
                ifl.viewFormatCount = 2u;
                ifl.pViewFormats = fmt_list;
                ici.pNext = &ifl;
            }
        }
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = rt.vk_fmt;
        ici.extent = {rt.width, rt.height, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (b.vk.pfn_vkCreateImage(b.device, &ici, nullptr, &rt.color_copy_img) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetImageMemoryRequirements(b.device, rt.color_copy_img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type_exact(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.mem_type_dev_local);
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &rt.color_copy_mem) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyImage(b.device, rt.color_copy_img, nullptr);
            rt.color_copy_img = VK_NULL_HANDLE;
            return false;
        }
        b.vk.pfn_vkBindImageMemory(b.device, rt.color_copy_img, rt.color_copy_mem, 0);

        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = rt.color_copy_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = rt.vk_fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &rt.color_copy_view) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyImage(b.device, rt.color_copy_img, nullptr);
            b.vk.pfn_vkFreeMemory(b.device, rt.color_copy_mem, nullptr);
            rt.color_copy_img = VK_NULL_HANDLE;
            rt.color_copy_mem = VK_NULL_HANDLE;
            return false;
        }
        if (want_srgb) {
            ivci.format = srgb_fmt;
            b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &rt.color_copy_view_srgb);
        }
        rt.color_copy_w = rt.width;
        rt.color_copy_h = rt.height;
        rt.color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        rt.color_copy_dirty = 1u;
    }

    if (!rt.color_copy_dirty && rt.color_copy_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        return true;
    }

    int32_t cx0 = 0, cy0 = 0;
    int32_t cx1 = static_cast<int32_t>(rt.width);
    int32_t cy1 = static_cast<int32_t>(rt.height);
    if (rt.color_copy_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        if (rt.color_dirty_x1 > rt.color_dirty_x0 && rt.color_dirty_y1 > rt.color_dirty_y0) {
            cx0 = rt.color_dirty_x0;
            cy0 = rt.color_dirty_y0;
            cx1 = rt.color_dirty_x1;
            cy1 = rt.color_dirty_y1;
        } else {
            /* DRS (sx, sy)-scaled active (viewport ∩ scissor) region */
            const float lw = static_cast<float>(rt.guest_w ? rt.guest_w : rt.width);
            const float lh = static_cast<float>(rt.guest_h ? rt.guest_h : rt.height);
            const float sx = static_cast<float>(rt.width) / std::max(lw, 1.0f);
            const float sy = static_cast<float>(rt.height) / std::max(lh, 1.0f);
            int32_t gx0 = static_cast<int32_t>(b.cur_vp_x);
            int32_t gy0 = static_cast<int32_t>(b.cur_vp_y);
            int32_t gx1 = gx0 + static_cast<int32_t>(b.cur_vp_w ? b.cur_vp_w : static_cast<uint32_t>(lw));
            int32_t gy1 = gy0 + static_cast<int32_t>(b.cur_vp_h ? b.cur_vp_h : static_cast<uint32_t>(lh));
            if (b.scissor_enable && b.cur_scissor.extent.width > 0 && b.cur_scissor.extent.height > 0) {
                gx0 = std::max<int32_t>(gx0, b.cur_scissor.offset.x);
                gy0 = std::max<int32_t>(gy0, b.cur_scissor.offset.y);
                gx1 = std::min<int32_t>(gx1, b.cur_scissor.offset.x + static_cast<int32_t>(b.cur_scissor.extent.width));
                gy1 = std::min<int32_t>(gy1, b.cur_scissor.offset.y + static_cast<int32_t>(b.cur_scissor.extent.height));
            }
            cx0 = std::max<int32_t>(0, std::min<int32_t>(static_cast<int32_t>(std::lround(gx0 * sx)), static_cast<int32_t>(rt.width)));
            cy0 = std::max<int32_t>(0, std::min<int32_t>(static_cast<int32_t>(std::lround(gy0 * sy)), static_cast<int32_t>(rt.height)));
            cx1 = std::max<int32_t>(cx0, std::min<int32_t>(static_cast<int32_t>(std::lround(gx1 * sx)), static_cast<int32_t>(rt.width)));
            cy1 = std::max<int32_t>(cy0, std::min<int32_t>(static_cast<int32_t>(std::lround(gy1 * sy)), static_cast<int32_t>(rt.height)));
        }
    }
    cx0 = std::max<int32_t>(0, std::min<int32_t>(cx0, static_cast<int32_t>(rt.width)));
    cy0 = std::max<int32_t>(0, std::min<int32_t>(cy0, static_cast<int32_t>(rt.height)));
    cx1 = std::max<int32_t>(cx0, std::min<int32_t>(cx1, static_cast<int32_t>(rt.width)));
    cy1 = std::max<int32_t>(cy0, std::min<int32_t>(cy1, static_cast<int32_t>(rt.height)));

    end_rendering_if_active(b);
    VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
    const VkImageLayout orig_rt_layout = rt.layout;

    if (cx1 > cx0 && cy1 > cy0) {
        transition_image_barrier(b, cmd, rt.image, VK_IMAGE_ASPECT_COLOR_BIT, orig_rt_layout,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        transition_image_barrier(b, cmd, rt.color_copy_img, VK_IMAGE_ASPECT_COLOR_BIT, rt.color_copy_layout,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                     VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        const uint32_t copy_w = static_cast<uint32_t>(cx1 - cx0);
        const uint32_t copy_h = static_cast<uint32_t>(cy1 - cy0);
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncCopyImagePayload cp{};
            cp.frame_idx = b.cur_frame;
            cp.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            cp.src_x = cx0;
            cp.src_y = cy0;
            cp.dst_x = cx0;
            cp.dst_y = cy0;
            cp.w = copy_w;
            cp.h = copy_h;
            cp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            cp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            cp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rt.image));
            cp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rt.color_copy_img));
            enc_push_and_wake(b, ENC_OP_COPY_IMAGE, &cp, sizeof(cp));
        } else if (b.vk.pfn_vkCmdCopyImage) {
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffset = {cx0, cy0, 0};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstOffset = {cx0, cy0, 0};
            region.extent = {copy_w, copy_h, 1};
            b.vk.pfn_vkCmdCopyImage(cmd, rt.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    rt.color_copy_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &region);
        }

        transition_image_barrier(b, cmd, rt.color_copy_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_READ_BIT);
        rt.color_copy_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        transition_image_barrier(b, cmd, rt.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    rt.color_copy_dirty = 0u;
    rt.color_dirty_x0 = 0;
    rt.color_dirty_y0 = 0;
    rt.color_dirty_x1 = 0;
    rt.color_dirty_y1 = 0;
    return rt.color_copy_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

static inline int is_rhw_decl_active(const AdrenoBackend &b) {
    if ((b.bound_fvf & 0x04u) != 0u) return 1;
    if (b.bound_vdecl != 0u) {
        auto dit = b.vdecls.find(b.bound_vdecl);
        if (dit != b.vdecls.end()) {
            for (const auto &e : dit->second.raw_elems) {
                if (e.usage == 9u /* POSITIONT */) return 1;
            }
        }
    }
    return 0;
}

TextureObj *active_color_target(AdrenoBackend &b) {
    if (b.bound_rt[0] == kNullSurfaceId) {
        return nullptr; /* Explicit D3D9 NULL RT0 unbind (depth-only shadow pass) */
    }
    if (b.bound_rt[0] != 0) {
        auto it = b.textures.find(b.bound_rt[0]);
        if (it != b.textures.end() && it->second.image != VK_NULL_HANDLE) {
            return &it->second;
        }
    }
    const bool ui_fallback =
        rhi_cbs().is_ui_pass() ||
        (b.composite_touched_this_frame != 0) ||
        (is_rhw_decl_active(b) && b.render_states[7] == 0u && b.render_states[194] == 0u &&
         rhi_cbs().get_current_pass() != DW8_RHI_PASS_POST_EFFECT);
    /* Keep rs194 linear->sRGB on scene_rt (using PS epilogue fallback if view_srgb is absent on Adreno TILE_MEMORY). */
    return ui_fallback ? &b.composite_rt : &b.scene_rt;
}

TextureObj *active_depth_target(AdrenoBackend &b) {
    if (b.bound_ds == kNullSurfaceId) {
        return nullptr; /* Explicit D3D9 NULL depth-stencil unbind */
    }
    /* Prevent 2D UI pass on composite_rt (3040x1904) from attaching ANY lower-resolution
     * scene_depth or promoted guest depth surface (which would clip renderArea to DRS dims). */
    if (b.bound_rt[0] == 0u && rhi_cbs().is_ui_pass()) return nullptr;
    if (b.bound_ds != 0) {
        auto it = b.textures.find(b.bound_ds);
        if (it != b.textures.end() && it->second.image != VK_NULL_HANDLE) {
            return &it->second;
        }
    }
    if (rhi_cbs().is_ui_pass()) return nullptr;
    return &b.scene_depth;
}

[[maybe_unused]] VkBuffer upload_transient_bytes(AdrenoBackend &b, const void *data, uint32_t bytes, VkBufferUsageFlags usage,
                                VkDeviceMemory &out_mem) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = std::max<uint32_t>(bytes, 64u);
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkMemoryRequirements mr{};
    b.vk.pfn_vkGetBufferMemoryRequirements(b.device, buf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_memory_type_exact(
        mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
    if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &out_mem) != VK_SUCCESS) {
        b.vk.pfn_vkDestroyBuffer(b.device, buf, nullptr);
        return VK_NULL_HANDLE;
    }
    b.vk.pfn_vkBindBufferMemory(b.device, buf, out_mem, 0);
    if (data && bytes > 0) {
        void *ptr = nullptr;
        if (b.vk.pfn_vkMapMemory(b.device, out_mem, 0, bytes, 0, &ptr) == VK_SUCCESS && ptr) {
            std::memcpy(ptr, data, bytes);
            b.vk.pfn_vkUnmapMemory(b.device, out_mem);
        }
    }
    return buf;
}

bool alloc_frame_geom_slice(AdrenoBackend &b, uint32_t bytes,
                            VkBuffer &out_buf, uint32_t &out_off, uint8_t *&out_ptr) {
    FrameSync &fs = b.frames[b.cur_frame];
    uint32_t off_u = (fs.dyn_geom_cursor + 15u) & ~15u;
    if (off_u + bytes <= fs.dyn_geom_cap && fs.dyn_geom_ptr && fs.dyn_geom_buf != VK_NULL_HANDLE) {
        fs.dyn_geom_cursor = off_u + bytes;
        out_buf = fs.dyn_geom_buf;
        out_off = off_u;
        out_ptr = fs.dyn_geom_ptr + off_u;
        return true;
    }
    for (OverflowDynBuf &og : fs.overflow_geoms) {
        uint32_t o2 = (og.cursor + 15u) & ~15u;
        if (o2 + bytes <= og.cap && og.ptr && og.buf != VK_NULL_HANDLE) {
            og.cursor = o2 + bytes;
            out_buf = og.buf;
            out_off = o2;
            out_ptr = og.ptr + o2;
            return true;
        }
    }
    OverflowDynBuf nob{};
    nob.cap = std::max<uint32_t>(fs.dyn_geom_cap, (bytes + 65535u) & ~65535u);
    VkBufferCreateInfo gbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    gbci.size = nob.cap;
    gbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    gbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &gbci, nullptr, &nob.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements gmr{};
    b.vk.pfn_vkGetBufferMemoryRequirements(b.device, nob.buf, &gmr);
    VkMemoryAllocateInfo gmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    gmai.allocationSize = gmr.size;
    gmai.memoryTypeIndex = find_memory_type_exact(
        gmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
    if (b.vk.pfn_vkAllocateMemory(b.device, &gmai, nullptr, &nob.mem) != VK_SUCCESS ||
        b.vk.pfn_vkBindBufferMemory(b.device, nob.buf, nob.mem, 0) != VK_SUCCESS ||
        b.vk.pfn_vkMapMemory(b.device, nob.mem, 0, nob.cap, 0, reinterpret_cast<void **>(&nob.ptr)) != VK_SUCCESS) {
        if (nob.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, nob.buf, nullptr);
        if (nob.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, nob.mem, nullptr);
        return false;
    }
    nob.cursor = bytes;
    out_buf = nob.buf;
    out_off = 0u;
    out_ptr = nob.ptr;
    fs.overflow_geoms.push_back(nob);
    return true;
}

static bool alloc_frame_single_desc_set(AdrenoBackend &b, VkDescriptorSetLayout layout, VkDescriptorSet &out_set) {
    FrameSync &fs = b.frames[b.cur_frame];
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &layout;

    if (fs.desc_pool != VK_NULL_HANDLE) {
        dsai.descriptorPool = fs.desc_pool;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, &out_set) == VK_SUCCESS) return true;
    }
    for (VkDescriptorPool odp : fs.overflow_desc_pools) {
        if (odp == VK_NULL_HANDLE) continue;
        dsai.descriptorPool = odp;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, &out_set) == VK_SUCCESS) return true;
    }
    VkDescriptorPool np = create_frame_desc_pool(b);
    if (np != VK_NULL_HANDLE) {
        fs.overflow_desc_pools.push_back(np);
        dsai.descriptorPool = np;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, &out_set) == VK_SUCCESS) return true;
    }
    return false;
}

static bool alloc_frame_desc_sets(AdrenoBackend &b, const VkDescriptorSetLayout layouts[3], VkDescriptorSet sets[3]) {
    FrameSync &fs = b.frames[b.cur_frame];
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorSetCount = 3;
    dsai.pSetLayouts = layouts;

    if (fs.desc_pool != VK_NULL_HANDLE) {
        dsai.descriptorPool = fs.desc_pool;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, sets) == VK_SUCCESS) return true;
    }
    for (VkDescriptorPool odp : fs.overflow_desc_pools) {
        if (odp == VK_NULL_HANDLE) continue;
        dsai.descriptorPool = odp;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, sets) == VK_SUCCESS) return true;
    }
    VkDescriptorPool np = create_frame_desc_pool(b);
    if (np != VK_NULL_HANDLE) {
        fs.overflow_desc_pools.push_back(np);
        dsai.descriptorPool = np;
        if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, sets) == VK_SUCCESS) return true;
    }
    return false;
}

static inline uint32_t compute_vs_dec3n_attr_mask(const AdrenoBackend &b) {
    if (b.bound_vs == 0u || (b.bound_vdecl == 0u && b.bound_fvf == 0u)) return 0u;
    auto sit = b.shaders.find(b.bound_vs);
    if (sit == b.shaders.end()) return 0u;
    std::vector<RawVertexElem> fvf_elems;
    const std::vector<RawVertexElem> *elems_ptr = nullptr;
    if (b.bound_vdecl != 0u) {
        auto dit = b.vdecls.find(b.bound_vdecl);
        if (dit != b.vdecls.end() && !dit->second.raw_elems.empty()) {
            elems_ptr = &dit->second.raw_elems;
        }
    }
    if (!elems_ptr && b.bound_fvf != 0u) {
        uint32_t fvf_stride = 0u;
        build_fvf_elems(b.bound_fvf, fvf_elems, fvf_stride);
        if (!fvf_elems.empty()) elems_ptr = &fvf_elems;
    }
    if (!elems_ptr) return 0u;

    const ShaderObj &vs = sit->second;
    const auto &raw_elems = *elems_ptr;
    auto find_elem = [&](uint8_t usage, uint8_t uindex) -> const RawVertexElem * {
        for (const auto &e : raw_elems) {
            if (e.usage == usage && e.usage_idx == uindex) return &e;
        }
        return nullptr;
    };

    uint32_t mask = 0u;
    for (uint32_t reg = 0u; reg < 16u; ++reg) {
        if (!((vs.input_mask >> reg) & 1u)) continue;
        const RawVertexElem *match = nullptr;
        if (vs.vs_in_decls[reg].declared) {
            match = find_elem(vs.vs_in_decls[reg].usage, vs.vs_in_decls[reg].uindex);
            if (!match && vs.vs_in_decls[reg].usage == 9u /* POSITIONT */) {
                match = find_elem(0u /* POSITION */, vs.vs_in_decls[reg].uindex);
            } else if (!match && vs.vs_in_decls[reg].usage == 0u) {
                match = find_elem(9u, vs.vs_in_decls[reg].uindex);
            }
        }
        if (!match && !vs.vs_in_decls[reg].declared && reg < raw_elems.size()) match = &raw_elems[reg];
        if (match) {
            if (match->type == 13u /* UDEC3 */ || match->type == 14u /* DEC3N */) {
                mask |= (1u << reg);
            } else if (match->type == 5u /* UBYTE4 -> R8G8B8A8_UNORM * 255.0f */) {
                mask |= (1u << (16u + reg));
            }
        }
    }
    return mask;
}

void prepare_draw_packet(AdrenoBackend &b, VkPipeline pipe,
                         VkBuffer vs_ubo_buf, uint32_t vs_ubo_off,
                         VkBuffer ps_ubo_buf, uint32_t ps_ubo_off,
                         uint32_t ffp_vs_flags, EncDrawPayload &pkt) {
    TextureObj *rt = active_color_target(b);
    TextureObj *ds = active_depth_target(b);
    TextureObj *vp_tgt = rt ? rt : ds;
    if (!vp_tgt) return;

    const bool is_main_rt = (rt != nullptr && b.bound_rt[0] == 0);
    const uint32_t tgt_w = vp_tgt->width ? vp_tgt->width : 1u;
    const uint32_t tgt_h = vp_tgt->height ? vp_tgt->height : 1u;
    const float logical_w = is_main_rt
                                ? static_cast<float>(std::max(b.guest_bb_w, 1u))
                                : static_cast<float>(vp_tgt->guest_w ? vp_tgt->guest_w : tgt_w);
    const float logical_h = is_main_rt
                                ? static_cast<float>(std::max(b.guest_bb_h, 1u))
                                : static_cast<float>(vp_tgt->guest_h ? vp_tgt->guest_h : tgt_h);
    const float sx = static_cast<float>(tgt_w) / logical_w;
    const float sy = static_cast<float>(tgt_h) / logical_h;
    const float guest_vw = static_cast<float>(b.cur_vp_w ? b.cur_vp_w : static_cast<uint32_t>(logical_w));
    const float guest_vh = static_cast<float>(b.cur_vp_h ? b.cur_vp_h : static_cast<uint32_t>(logical_h));
    const float vx = static_cast<float>(b.cur_vp_x) * sx;
    const float vy = static_cast<float>(b.cur_vp_y) * sy;
    const float vw = guest_vw * sx;
    const float vh = guest_vh * sy;

    VkViewport vp{};
    vp.x = vx;
    vp.y = vy + vh; /* Negative viewport height (VK_KHR_maintenance1 / 1.4) */
    vp.width = vw;
    vp.height = -vh;
    vp.minDepth = b.cur_vp_minz;
    vp.maxDepth = b.cur_vp_maxz;

    VkRect2D sc{{0, 0}, {tgt_w, tgt_h}};
    if (b.scissor_enable && b.cur_scissor.extent.width > 0 && b.cur_scissor.extent.height > 0) {
        int32_t sx0 = static_cast<int32_t>(std::lround(b.cur_scissor.offset.x * sx));
        int32_t sy0 = static_cast<int32_t>(std::lround(b.cur_scissor.offset.y * sy));
        int32_t sx1 = static_cast<int32_t>(std::lround((b.cur_scissor.offset.x + static_cast<int32_t>(b.cur_scissor.extent.width)) * sx));
        int32_t sy1 = static_cast<int32_t>(std::lround((b.cur_scissor.offset.y + static_cast<int32_t>(b.cur_scissor.extent.height)) * sy));
        sx0 = std::max<int32_t>(0, std::min<int32_t>(sx0, static_cast<int32_t>(tgt_w)));
        sy0 = std::max<int32_t>(0, std::min<int32_t>(sy0, static_cast<int32_t>(tgt_h)));
        sx1 = std::max<int32_t>(sx0, std::min<int32_t>(sx1, static_cast<int32_t>(tgt_w)));
        sy1 = std::max<int32_t>(sy0, std::min<int32_t>(sy1, static_cast<int32_t>(tgt_h)));
        sc = {{sx0, sy0}, {static_cast<uint32_t>(sx1 - sx0), static_cast<uint32_t>(sy1 - sy0)}};
    }

    b.push_consts.vs_inv_vp[0] = 1.0f / std::max(guest_vw, 1.0f);
    b.push_consts.vs_inv_vp[1] = 1.0f / std::max(guest_vh, 1.0f);
    b.push_consts.ps_vpos_scale[0] = 1.0f / std::max(sx, 1e-4f);
    b.push_consts.ps_vpos_scale[1] = 1.0f / std::max(sy, 1e-4f);
    if (b.bound_vs == 0) b.push_consts.vs_bool_mask = ffp_vs_flags;
    if (b.bound_ps == 0) {
        b.push_consts.ps_bool_mask = compute_ffp_ps_flags(b);
        b.push_consts.ps_sampler_dref_mask = b.render_states[60]; /* D3DRS_TEXTUREFACTOR */
        b.push_consts.ps_sampler_proj_mask = 0u;
    } else {
        /* Recompute shadow-compare (non-INTZ depth) and projected UV masks cleanly for SM3.0 PS */
        uint32_t dref_mask = 0u;
        uint32_t proj_mask = 0u;
        for (uint32_t s = 0; s < 16u; ++s) {
            uint32_t tid = b.bound_tex[s];
            if (tid != 0u) {
                auto it = b.textures.find(tid);
                if (it != b.textures.end() && it->second.is_depth && !is_depth_texture_format(it->second.d3d_fmt)) {
                    dref_mask |= (1u << s);
                }
            }
            if (s < 8u && (b.tss_states[s][24] & 256u) != 0u /* D3DTTFF_PROJECTED */) {
                proj_mask |= (1u << s);
            }
        }
        b.push_consts.ps_sampler_dref_mask = dref_mask;
        b.push_consts.ps_sampler_proj_mask = proj_mask;
    }
    b.push_consts.ps_alpha_ref = (b.render_states[24] & 0xFFu) / 255.0f;
    b.push_consts.vs_clip_plane_mask = b.render_states[152] & 0x3Fu;
    b.push_consts.vs_dec3n_attr_mask = compute_vs_dec3n_attr_mask(b);
    {
        float ptsz = 1.0f, ptmx = 64.0f;
        if (b.render_states[154] != 0u) std::memcpy(&ptsz, &b.render_states[154], sizeof(float));
        if (b.render_states[166] != 0u) std::memcpy(&ptmx, &b.render_states[166], sizeof(float));
        if (!std::isfinite(ptsz) || ptsz <= 0.0f) ptsz = 1.0f;
        if (!std::isfinite(ptmx) || ptmx < 1.0f) ptmx = 64.0f;
        b.push_consts.vs_point_size = ptsz;
        b.push_consts.vs_point_max = ptmx;
    }

    /* Per-frame memoized descriptor sets for Set 0 (UBOs b0/b1), Set 1 (Samplers 0..19), Set 2 (LocalRead)
     * without ever mutating an already-bound set or resetting a pool mid-frame. */
    FrameSync &fs = b.frames[b.cur_frame];
    VkBuffer ub0 = (vs_ubo_buf != VK_NULL_HANDLE) ? vs_ubo_buf : fs.dyn_ubo_buf;
    VkBuffer ub1 = (ps_ubo_buf != VK_NULL_HANDLE) ? ps_ubo_buf : fs.dyn_ubo_buf;
    VkDescriptorBufferInfo vs_ubi{ub0, 0, 4448u};
    VkDescriptorBufferInfo ps_ubi{ub1, 0, 4448u};

    /* Set 1 Samplers: use depth_copy_view for simultaneous INTZ depth test+sample,
     * depth-only sample_view for non-active depth textures, and guard color RT feedback loops. */
    VkDescriptorImageInfo img_infos[kMaxSamplers]{};
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        VkImageView iv = b.dummy_white_tex.view;
        uint32_t tid = b.bound_tex[s];
        if (tid != 0) {
            bool is_active_rt = false;
            for (uint32_t rti = 0; rti < kMaxRenderTargets && !is_active_rt; ++rti) {
                if (tid == b.bound_rt[rti]) is_active_rt = true;
            }
            if (tid == b.bound_ds && b.bound_ds != kNullSurfaceId) {
                auto it = b.textures.find(tid);
                if (it != b.textures.end() && it->second.depth_copy_view != VK_NULL_HANDLE &&
                    it->second.depth_copy_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    iv = it->second.depth_copy_view;
                }
            } else if (is_active_rt) {
                if (ops_env_default_on("DW8_VK_RT_SNAPSHOT")) {
                    auto it = b.textures.find(tid);
                    if (it != b.textures.end() && it->second.color_copy_view != VK_NULL_HANDLE &&
                        it->second.color_copy_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        const bool srgb_tex = (b.sampler_states[s][11] != 0u) &&
                                              (it->second.color_copy_view_srgb != VK_NULL_HANDLE);
                        iv = srgb_tex ? it->second.color_copy_view_srgb : it->second.color_copy_view;
                    }
                }
            } else {
                auto it = b.textures.find(tid);
                if (it != b.textures.end() && it->second.view != VK_NULL_HANDLE &&
                    it->second.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    if (it->second.is_depth && it->second.sample_view != VK_NULL_HANDLE) {
                        iv = it->second.sample_view;
                    } else {
                        const bool srgb_tex = (b.sampler_states[s][11] != 0u) && (it->second.view_srgb != VK_NULL_HANDLE);
                        iv = srgb_tex ? it->second.view_srgb : it->second.view;
                    }
                }
            }
        }
        img_infos[s] = {get_or_create_sampler(b, s), iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }

    /* Set 2 LocalRead bindings: bind scene_rt / secondary G-Buffer RTs only when local_read
     * is enabled (images carry VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) and in SHADER_READ_ONLY_OPTIMAL. */
    VkDescriptorImageInfo lr_infos[5]{};
    for (uint32_t i = 0; i < 5u; ++i) {
        lr_infos[i] = {VK_NULL_HANDLE, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    if (b.has_local_read) {
        if (rt != &b.scene_rt && b.scene_rt.view != VK_NULL_HANDLE &&
            b.scene_rt.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            lr_infos[0] = {VK_NULL_HANDLE, b.scene_rt.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        }
        for (uint32_t rti = 1u; rti < kMaxRenderTargets; ++rti) {
            if (b.bound_rt[rti] != 0 && b.bound_rt[rti] != kNullSurfaceId) {
                auto rit = b.textures.find(b.bound_rt[rti]);
                if (rit != b.textures.end() && &rit->second != rt &&
                    rit->second.view != VK_NULL_HANDLE &&
                    rit->second.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    lr_infos[rti] = {VK_NULL_HANDLE, rit->second.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                }
            }
        }
    }

    VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkWriteDescriptorSet writes[4]{};
    uint32_t write_cnt = 0u;

    if (fs.cached_set0 != VK_NULL_HANDLE &&
        fs.cached_set0_ub0 == ub0 && fs.cached_set0_ub1 == ub1) {
        sets[0] = fs.cached_set0;
    } else {
        if (!alloc_frame_single_desc_set(b, b.set0_ubo_layout, sets[0])) return;
        writes[write_cnt++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &vs_ubi, nullptr};
        writes[write_cnt++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ps_ubi, nullptr};
        fs.cached_set0 = sets[0];
        fs.cached_set0_ub0 = ub0;
        fs.cached_set0_ub1 = ub1;
    }

    auto desc_imgs_eq = [](const VkDescriptorImageInfo *a, const VkDescriptorImageInfo *b_arr, size_t n) -> bool {
        for (size_t i = 0; i < n; ++i) {
            if (a[i].sampler != b_arr[i].sampler ||
                a[i].imageView != b_arr[i].imageView ||
                a[i].imageLayout != b_arr[i].imageLayout) {
                return false;
            }
        }
        return true;
    };

    if (fs.cached_set1 != VK_NULL_HANDLE &&
        desc_imgs_eq(fs.cached_set1_imgs, img_infos, kMaxSamplers)) {
        sets[1] = fs.cached_set1;
    } else {
        if (!alloc_frame_single_desc_set(b, b.set1_samp_layout, sets[1])) return;
        writes[write_cnt++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, kMaxSamplers,
                               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, img_infos, nullptr, nullptr};
        fs.cached_set1 = sets[1];
        for (uint32_t i = 0; i < kMaxSamplers; ++i) fs.cached_set1_imgs[i] = img_infos[i];
    }

    if (fs.cached_set2 != VK_NULL_HANDLE &&
        desc_imgs_eq(fs.cached_set2_lrs, lr_infos, 5u)) {
        sets[2] = fs.cached_set2;
    } else {
        if (!alloc_frame_single_desc_set(b, b.set2_local_layout, sets[2])) return;
        writes[write_cnt++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 5,
                               VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, lr_infos, nullptr, nullptr};
        fs.cached_set2 = sets[2];
        for (uint32_t i = 0; i < 5u; ++i) fs.cached_set2_lrs[i] = lr_infos[i];
    }

    if (write_cnt > 0u) {
        b.vk.pfn_vkUpdateDescriptorSets(b.device, write_cnt, writes, 0, nullptr);
    }

    float db_const = 0.0f, db_slope = 0.0f;
    std::memcpy(&db_const, &b.render_states[195], sizeof(float));
    std::memcpy(&db_slope, &b.render_states[175], sizeof(float));
    if (!std::isfinite(db_const)) db_const = 0.0f;
    if (!std::isfinite(db_slope)) db_slope = 0.0f;
    const float user_db_scale = ops_env_float("DW8_VK_DEPTH_BIAS_SCALE", 1.0f);
    const VkFormat active_ds_fmt = ds ? ds->vk_fmt : b.depth_vk_fmt;
    const float db_scale = dw8_vk_depth_bias_scale_for_format(static_cast<uint32_t>(active_ds_fmt));
    db_const = std::max(-16777216.0f, std::min(16777216.0f, db_const * db_scale * user_db_scale));
    db_slope = std::max(-16.0f, std::min(16.0f, db_slope * user_db_scale));

    const uint32_t bf_argb = b.render_states[193]; /* D3DRS_BLENDFACTOR (0xAARRGGBB) */
    pkt.frame_idx = b.cur_frame;
    pkt.pipe_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pipe));
    pkt.vp = vp;
    pkt.scissor = sc;
    pkt.pc = b.push_consts;
    pkt.sets_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[0]));
    pkt.sets_u64[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[1]));
    pkt.sets_u64[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[2]));
    pkt.dyn_offs[0] = vs_ubo_off;
    pkt.dyn_offs[1] = ps_ubo_off;
    pkt.dummy_vb_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.dummy_attr_buf));
    pkt.depth_bias_const = db_const;
    pkt.depth_bias_slope = db_slope;
    pkt.depth_bias_clamp = 0.0f;
    pkt.stencil_ref = b.render_states[57];
    pkt.blend_consts[0] = ((bf_argb >> 16) & 0xFFu) / 255.0f;
    pkt.blend_consts[1] = ((bf_argb >>  8) & 0xFFu) / 255.0f;
    pkt.blend_consts[2] = ( bf_argb        & 0xFFu) / 255.0f;
    pkt.blend_consts[3] = ((bf_argb >> 24) & 0xFFu) / 255.0f;
    pkt.stencil_compare_mask = b.render_states[58];
    pkt.stencil_write_mask   = b.render_states[59];

    /* Mark DRS-scaled active region dirty on bound color targets for lazy color RT snapshot */
    const int32_t vx0 = static_cast<int32_t>(std::floor(vx));
    const int32_t vy0 = static_cast<int32_t>(std::floor(vy));
    const int32_t vx1 = static_cast<int32_t>(std::ceil(vx + vw));
    const int32_t vy1 = static_cast<int32_t>(std::ceil(vy + vh));
    const int32_t dx0 = std::max<int32_t>(vx0, sc.offset.x);
    const int32_t dy0 = std::max<int32_t>(vy0, sc.offset.y);
    const int32_t dx1 = std::min<int32_t>(vx1, sc.offset.x + static_cast<int32_t>(sc.extent.width));
    const int32_t dy1 = std::min<int32_t>(vy1, sc.offset.y + static_cast<int32_t>(sc.extent.height));
    if (rt != nullptr) {
        mark_color_rt_dirty_rect(*rt, dx0, dy0, dx1, dy1);
        if (b.bound_rt[0] != 0u) {
            for (uint32_t i = 1u; i < kMaxRenderTargets; ++i) {
                if (b.bound_rt[i] != 0u && b.bound_rt[i] != kNullSurfaceId) {
                    auto rit = b.textures.find(b.bound_rt[i]);
                    if (rit != b.textures.end()) mark_color_rt_dirty_rect(rit->second, dx0, dy0, dx1, dy1);
                }
            }
        }
    }
}

void flush_dirty_constants_to_ubo(AdrenoBackend &b,
                                  VkBuffer &out_vs_buf, uint32_t &out_vs_off,
                                  VkBuffer &out_ps_buf, uint32_t &out_ps_off) {
    uint32_t vs_min = 0, vs_cnt = 0, ps_min = 0, ps_cnt = 0;
    const int dirty_mask = rhi_cbs().coalesce_dirty_constants(&vs_min, &vs_cnt, &ps_min, &ps_cnt);
    const dw8_rhi_shader_const_view_t *cs = rhi_cbs().get_const_state();
    FrameSync &fs = b.frames[b.cur_frame];
    const uint64_t fid = b.monotonic_frame_counter;

    const bool need_vs = (fs.ubo_frame_id != fid) || ((dirty_mask & 1) != 0) || ((dirty_mask & 4) != 0) ||
                         (b.clip_planes_dirty != 0) || (fs.cur_vs_ubo_buf == VK_NULL_HANDLE);
    const bool need_ps = (fs.ubo_frame_id != fid) || ((dirty_mask & 2) != 0) || ((dirty_mask & 4) != 0) ||
                         (fs.cur_ps_ubo_buf == VK_NULL_HANDLE);

    if (need_vs) {
        uint8_t vs_block[4448]{};
        std::memcpy(vs_block, cs->vs_c, sizeof(cs->vs_c));             /* 0..4096: float4[256] */
        std::memcpy(vs_block + 4096, cs->vs_i, sizeof(cs->vs_i));      /* 4096..4352: int4[16] */
        std::memcpy(vs_block + 4352, b.clip_planes, sizeof(b.clip_planes)); /* 4352..4448: clip_planes[6] */
        fs.cur_vs_ubo_off = alloc_frame_ubo_slice(b, vs_block, 4448u, &fs.cur_vs_ubo_buf);
        b.clip_planes_dirty = 0;
    }
    if (need_ps) {
        uint8_t ps_block[4448]{};
        std::memcpy(ps_block, cs->ps_c, sizeof(cs->ps_c));             /* 0..3584: float4[224] inside float4[256] */
        std::memcpy(ps_block + 4096, cs->ps_i, sizeof(cs->ps_i));      /* 4096..4352: int4[16] */
        fs.cur_ps_ubo_off = alloc_frame_ubo_slice(b, ps_block, 4448u, &fs.cur_ps_ubo_buf);
    }
    fs.ubo_frame_id = fid;

    out_vs_buf = fs.cur_vs_ubo_buf;
    out_vs_off = fs.cur_vs_ubo_off;
    out_ps_buf = fs.cur_ps_ubo_buf;
    out_ps_off = fs.cur_ps_ubo_off;
    b.push_consts.vs_bool_mask = cs->vs_bool_mask;
    b.push_consts.ps_bool_mask = cs->ps_bool_mask;
}

} /* namespace */

VkFormat d3d_to_vk_format_dim(uint32_t d3d_fmt, int *out_is_depth, bool is_3d) {
    if (out_is_depth) *out_is_depth = 0;
    AdrenoBackend &b = backend();
    const dw8_d3d9_fmt_info_t *info = dw8_d3d9_fmt_lookup(d3d_fmt);
    if (!info) return VK_FORMAT_B8G8R8A8_UNORM;
    if (info->is_depth) {
        if (out_is_depth) *out_is_depth = 1;
        VkFormat dcand = static_cast<VkFormat>(info->vk_fmt);
        if (dcand == VK_FORMAT_D16_UNORM || dcand == VK_FORMAT_D32_SFLOAT) {
            if (b.phys != VK_NULL_HANDLE && b.vk.pfn_vkGetPhysicalDeviceFormatProperties) {
                VkFormatProperties fp{};
                b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, dcand, &fp);
                constexpr VkFormatFeatureFlags kReqDepth =
                    VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                if ((fp.optimalTilingFeatures & kReqDepth) == kReqDepth) {
                    return dcand;
                }
                if (dcand == VK_FORMAT_D32_SFLOAT) {
                    VkFormatProperties fp2{};
                    b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp2);
                    if ((fp2.optimalTilingFeatures & kReqDepth) == kReqDepth) {
                        return VK_FORMAT_D32_SFLOAT_S8_UINT;
                    }
                }
            }
        }
        return b.depth_vk_fmt;
    }
    if (info->d3d_fmt == DW8_D3DFMT_NULL) {
        return VK_FORMAT_B8G8R8A8_UNORM;
    }
    constexpr VkFormatFeatureFlags kReqSampled =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (info->is_bc) {
        if (is_3d || !native_bc_enabled(b)) {
            return VK_FORMAT_B8G8R8A8_UNORM;
        }
        VkFormat bc_fmt = static_cast<VkFormat>(info->vk_fmt);
        if (b.phys != VK_NULL_HANDLE && b.vk.pfn_vkGetPhysicalDeviceFormatProperties) {
            VkFormatProperties fp{};
            b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, bc_fmt, &fp);
            if ((fp.optimalTilingFeatures & kReqSampled) != kReqSampled) {
                return VK_FORMAT_B8G8R8A8_UNORM;
            }
        }
        return bc_fmt;
    }
    VkFormat cand = static_cast<VkFormat>(info->vk_fmt);
    if (cand == VK_FORMAT_UNDEFINED) {
        return VK_FORMAT_B8G8R8A8_UNORM;
    }
    if (b.phys != VK_NULL_HANDLE && b.vk.pfn_vkGetPhysicalDeviceFormatProperties) {
        VkFormatProperties fp{};
        b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, cand, &fp);
        if ((fp.optimalTilingFeatures & kReqSampled) != kReqSampled) {
            return VK_FORMAT_B8G8R8A8_UNORM;
        }
    }
    return cand;
}

VkFormat d3d_to_vk_format(uint32_t d3d_fmt, int *out_is_depth) {
    return d3d_to_vk_format_dim(d3d_fmt, out_is_depth, false);
}

static VkPipeline build_pipeline_from_attrs(AdrenoBackend &b, const PsoKey &key,
                                          VkShaderModule vs_mod, VkShaderModule ps_mod,
                                          const std::vector<VertexAttrDesc> &attrs);

void transition_image_barrier(AdrenoBackend &b, VkCommandBuffer cmd, VkImage img,
                              VkImageAspectFlags aspect, VkImageLayout old_layout,
                              VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
                              VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                              VkAccessFlags2 dst_access) {
    if (img == VK_NULL_HANDLE || old_layout == new_layout) return;
    if (b.enc_running.load(std::memory_order_acquire) && cmd == b.frames[b.cur_frame].cmd) {
        EncImgBarrierPayload p{};
        p.frame_idx = b.cur_frame;
        p.src_qf = VK_QUEUE_FAMILY_IGNORED;
        p.dst_qf = VK_QUEUE_FAMILY_IGNORED;
        p.aspect = aspect;
        p.old_layout = static_cast<uint32_t>(old_layout);
        p.new_layout = static_cast<uint32_t>(new_layout);
        p.base_layer = 0u;
        p.layer_count = 1u;
        p.image_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(img));
        p.src_stage = src_stage;
        p.src_access = src_access;
        p.dst_stage = dst_stage;
        p.dst_access = dst_access;
        enc_push_and_wake(b, ENC_OP_IMG_BARRIER, &p, sizeof(p));
        return;
    }
    VkImageMemoryBarrier2 imb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    imb.srcStageMask = src_stage;
    imb.srcAccessMask = src_access;
    imb.dstStageMask = dst_stage;
    imb.dstAccessMask = dst_access;
    imb.oldLayout = old_layout;
    imb.newLayout = new_layout;
    imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.image = img;
    imb.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};

    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &imb;
    b.vk.pfn_vkCmdPipelineBarrier2(cmd, &di);
}

VkCommandBuffer ensure_frame_cmd_begun(AdrenoBackend &b) {
    FrameSync &fs = b.frames[b.cur_frame];
    if (!b.recording_frame) {
        flush_enc_worker(b);
        const uint32_t max_frame_waits =
            (b.phys_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 8u : 1u;
        VkResult wr = VK_TIMEOUT;
        for (uint32_t wi = 0; wi < max_frame_waits && wr == VK_TIMEOUT; ++wi) {
            wr = b.vk.pfn_vkWaitForFences(b.device, 1, &fs.in_flight, VK_TRUE, kFenceTimeoutNs);
            if (wr == VK_TIMEOUT && max_frame_waits > 1u && dw8_watchdog_heartbeat) {
                dw8_watchdog_heartbeat(1);
            }
        }
        if (wr == VK_ERROR_DEVICE_LOST || wr == VK_TIMEOUT) {
            dw8_vk_handle_device_lost();
        }
        if (wr == VK_SUCCESS) {
            const int8_t completed_slot = static_cast<int8_t>(b.cur_frame);
            if (b.scene_rt.rb_slot_valid[b.cur_frame] != 0u) {
                b.scene_rt.rb_latest_completed_slot = completed_slot;
            }
            for (auto &kv : b.textures) {
                TextureObj &tx = kv.second;
                if (tx.rb_slot_valid[b.cur_frame] != 0u) {
                    tx.rb_latest_completed_slot = completed_slot;
                }
            }
        }
        FrameSync &fs_cur = b.frames[b.cur_frame];
        flush_deferred_destroys(b, fs_cur);
        for (OverflowDynBuf &ob : fs_cur.overflow_ubos) {
            if (ob.ptr && ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, ob.mem);
            if (ob.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, ob.buf, nullptr);
            if (ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, ob.mem, nullptr);
        }
        fs_cur.overflow_ubos.clear();
        for (OverflowDynBuf &og : fs_cur.overflow_geoms) {
            if (og.ptr && og.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, og.mem);
            if (og.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, og.buf, nullptr);
            if (og.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, og.mem, nullptr);
        }
        fs_cur.overflow_geoms.clear();

        b.vk.pfn_vkResetCommandPool(b.device, fs_cur.cmd_pool, 0);
        if (fs_cur.desc_pool != VK_NULL_HANDLE && b.vk.pfn_vkResetDescriptorPool) {
            b.vk.pfn_vkResetDescriptorPool(b.device, fs_cur.desc_pool, 0);
        }
        for (VkDescriptorPool odp : fs_cur.overflow_desc_pools) {
            if (odp != VK_NULL_HANDLE && b.vk.pfn_vkResetDescriptorPool) {
                b.vk.pfn_vkResetDescriptorPool(b.device, odp, 0);
            }
        }
        fs_cur.dyn_ubo_cursor = 0;
        fs_cur.dyn_geom_cursor = 0;
        fs_cur.cur_vs_ubo_buf = VK_NULL_HANDLE;
        fs_cur.cur_ps_ubo_buf = VK_NULL_HANDLE;
        fs_cur.ubo_frame_id = UINT64_MAX;
        fs_cur.cached_set0 = VK_NULL_HANDLE;
        fs_cur.cached_set1 = VK_NULL_HANDLE;
        fs_cur.cached_set2 = VK_NULL_HANDLE;

        if (b.enc_running.load(std::memory_order_acquire)) {
            EncBeginFramePayload bfp{b.cur_frame};
            enc_push_and_wake(b, ENC_OP_BEGIN_FRAME, &bfp, sizeof(bfp));
        } else {
            VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            b.vk.pfn_vkBeginCommandBuffer(fs_cur.cmd, &cbbi);
        }
        b.recording_frame = 1;
        return fs_cur.cmd;
    }
    return fs.cmd;
}

/* SEALED in Phase A: legacy 1-RT SGSR2 path left key.rt_count=0 and caused white haze.
 * Enum values 10/11 remain reserved for Phase E true dual-RT SGSR2 (must set key.rt_count=2u). */
static VkPipeline get_or_build_sgsr2_pso(AdrenoBackend & /*b*/) {
    return VK_NULL_HANDLE;
}

static VkPipeline get_or_build_cas_pso(AdrenoBackend &b) {
    if (b.builtin_vs_quad == VK_NULL_HANDLE || b.builtin_ps_cas == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    PsoKey key{};
    key.vs_hash = 1ULL;
    key.ps_hash = 0xBEEF0003ULL;
    key.vdecl_hash = 0u;
    key.prim_topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    key.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    key.rt_count = 1u;
    key.depth_format = VK_FORMAT_UNDEFINED; /* No depth attachment on resolve pass */
    key.cull_mode = VK_CULL_MODE_NONE;
    key.depth_stencil_key = 0u | (0u << 1) | (4u << 2);
    key.blend_key = (0xFu << 24);
    auto it = b.pso_cache.find(key);
    if (it != b.pso_cache.end()) {
        b.telemetry.pso_hits++;
        return it->second;
    }
    b.telemetry.pso_misses++;
    std::vector<VertexAttrDesc> empty_attrs;
    return build_pipeline_from_attrs(b, key, b.builtin_vs_quad, b.builtin_ps_cas, empty_attrs);
}

static VkPipeline get_or_build_spatial_cr_cas_pso(AdrenoBackend &b) {
    if (b.builtin_vs_quad == VK_NULL_HANDLE || b.builtin_ps_spatial_cr_cas == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    PsoKey key{};
    key.vs_hash = 1ULL;
    key.ps_hash = 0xBEEF0004ULL;
    key.vdecl_hash = 0u;
    key.prim_topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    key.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    key.rt_count = 1u;
    key.depth_format = VK_FORMAT_UNDEFINED; /* Strictly zero depth attachment */
    key.cull_mode = VK_CULL_MODE_NONE;
    key.depth_stencil_key = 0u | (0u << 1) | (4u << 2);
    key.blend_key = (0xFu << 24);
    auto it = b.pso_cache.find(key);
    if (it != b.pso_cache.end()) {
        b.telemetry.pso_hits++;
        return it->second;
    }
    b.telemetry.pso_misses++;
    std::vector<VertexAttrDesc> empty_attrs;
    return build_pipeline_from_attrs(b, key, b.builtin_vs_quad, b.builtin_ps_spatial_cr_cas, empty_attrs);
}

static VkPipeline get_or_build_gamma_lut_pso(AdrenoBackend &b) {
    if (b.builtin_vs_quad == VK_NULL_HANDLE || b.builtin_ps_gamma_lut == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    PsoKey key{};
    key.vs_hash = 1ULL;
    key.ps_hash = 0xBEEF0005ULL;
    key.vdecl_hash = 0u;
    key.prim_topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    key.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    key.rt_count = 1u;
    key.depth_format = VK_FORMAT_UNDEFINED;
    key.cull_mode = VK_CULL_MODE_NONE;
    key.depth_stencil_key = 0u | (0u << 1) | (4u << 2);
    key.blend_key = (0xFu << 24);
    auto it = b.pso_cache.find(key);
    if (it != b.pso_cache.end()) {
        b.telemetry.pso_hits++;
        return it->second;
    }
    b.telemetry.pso_misses++;
    std::vector<VertexAttrDesc> empty_attrs;
    return build_pipeline_from_attrs(b, key, b.builtin_vs_quad, b.builtin_ps_gamma_lut, empty_attrs);
}

static bool apply_post_upscale_gamma_lut(AdrenoBackend &b, VkCommandBuffer cmd, TextureObj &in_tex) {
    if (in_tex.image == VK_NULL_HANDLE || in_tex.view == VK_NULL_HANDLE ||
        in_tex.width == 0u || in_tex.height == 0u) {
        return false;
    }
    VkPipeline pipe = get_or_build_gamma_lut_pso(b);
    if (pipe == VK_NULL_HANDLE) return false;

    /* 1. Lazily create 256x3 16-bit Gamma LUT texture (R16_UNORM, fallback R16G16B16A16_UNORM) */
    if (b.gamma_lut_tex.image == VK_NULL_HANDLE) {
        VkFormat lut_fmt = VK_FORMAT_R16_UNORM;
        if (b.phys != VK_NULL_HANDLE && b.vk.pfn_vkGetPhysicalDeviceFormatProperties) {
            VkFormatProperties fp{};
            b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, VK_FORMAT_R16_UNORM, &fp);
            constexpr VkFormatFeatureFlags kReq =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            if ((fp.optimalTilingFeatures & kReq) != kReq) {
                lut_fmt = VK_FORMAT_R16G16B16A16_UNORM;
            }
        }
        b.gamma_lut_tex.levels = 1u;
        allocate_image_with_tile_fallback(
            b.gamma_lut_tex, 0u,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            256u, 3u, lut_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
        if (b.gamma_lut_tex.image == VK_NULL_HANDLE) return false;
        b.gamma_lut_dirty = 1;
    }

    /* 2. Lazily create post-upscale gamma_out_rt matching in_tex (3040x1904) */
    if (b.gamma_out_rt.image != VK_NULL_HANDLE &&
        (b.gamma_out_rt.width != in_tex.width || b.gamma_out_rt.height != in_tex.height)) {
        queue_deferred_destroy_tex(b, b.gamma_out_rt);
        b.gamma_out_rt = TextureObj{};
    }
    if (b.gamma_out_rt.image == VK_NULL_HANDLE) {
        b.gamma_out_rt.is_rt = 1;
        b.gamma_out_rt.levels = 1u;
        allocate_image_with_tile_fallback(
            b.gamma_out_rt, 0u,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            in_tex.width, in_tex.height, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
        if (b.gamma_out_rt.image == VK_NULL_HANDLE) return false;
    }

    /* 3. Upload 256x3 ramp on QF[0] per-frame staging buffer when dirty */
    if (b.gamma_lut_dirty || b.gamma_lut_tex.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        const bool is_rgba16 = (b.gamma_lut_tex.vk_fmt == VK_FORMAT_R16G16B16A16_UNORM);
        const uint32_t lut_bytes = is_rgba16 ? (256u * 3u * 8u) : (256u * 3u * 2u);
        VkBuffer sbuf = VK_NULL_HANDLE;
        uint32_t soff = 0u;
        uint8_t *sptr = nullptr;
        if (!alloc_frame_geom_slice(b, lut_bytes, sbuf, soff, sptr) || !sptr) return false;
        if (is_rgba16) {
            uint16_t *dst16 = reinterpret_cast<uint16_t *>(sptr);
            for (uint32_t ch = 0; ch < 3u; ++ch) {
                for (uint32_t i = 0; i < 256u; ++i) {
                    const size_t base = (static_cast<size_t>(ch) * 256u + i) * 4u;
                    dst16[base + 0] = b.gamma_ramp[ch][i];
                    dst16[base + 1] = 0u;
                    dst16[base + 2] = 0u;
                    dst16[base + 3] = 65535u;
                }
            }
        } else {
            std::memcpy(sptr, b.gamma_ramp, sizeof(b.gamma_ramp));
        }

        transition_image_barrier(b, cmd, b.gamma_lut_tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 b.gamma_lut_tex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncCopyBufToImgPayload cbi{};
            cbi.frame_idx = b.cur_frame;
            cbi.buf_off = soff;
            cbi.w = 256u;
            cbi.h = 3u;
            cbi.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            cbi.buf_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sbuf));
            cbi.img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.gamma_lut_tex.image));
            enc_push_and_wake(b, ENC_OP_COPY_BUF_TO_IMG, &cbi, sizeof(cbi));
        } else if (b.vk.pfn_vkCmdCopyBufferToImage) {
            VkBufferImageCopy bic{};
            bic.bufferOffset = soff;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {256u, 3u, 1u};
            b.vk.pfn_vkCmdCopyBufferToImage(cmd, sbuf, b.gamma_lut_tex.image,
                                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        }
        transition_image_barrier(b, cmd, b.gamma_lut_tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        b.gamma_lut_tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.gamma_lut_dirty = 0;
    }

    /* 4. Execute fullscreen post-SPATIAL_CR_CAS Gamma LUT pass: in_tex + gamma_lut_tex -> gamma_out_rt */
    const bool enc = b.enc_running.load(std::memory_order_acquire);
    transition_image_barrier(b, cmd, in_tex.image, VK_IMAGE_ASPECT_COLOR_BIT, in_tex.layout,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    in_tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const bool clear_gamma_out = (b.gamma_out_rt.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    transition_image_barrier(b, cmd, b.gamma_out_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.gamma_out_rt.layout,
                             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    b.gamma_out_rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    uint8_t zero_ubo[4448]{};
    VkBuffer ub_buf = VK_NULL_HANDLE;
    uint32_t ub_off = alloc_frame_ubo_slice(b, zero_ubo, 4448u, &ub_buf);

    VkDescriptorSetLayout layouts[3] = {b.set0_ubo_layout, b.set1_samp_layout, b.set2_local_layout};
    VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (!alloc_frame_desc_sets(b, layouts, sets) || sets[0] == VK_NULL_HANDLE) return false;

    VkDescriptorBufferInfo ubi{ub_buf, 0, 4448u};
    VkDescriptorImageInfo imgs[kMaxSamplers]{};
    VkSampler lut_samp = (b.gamma_lut_sampler != VK_NULL_HANDLE) ? b.gamma_lut_sampler : b.default_sampler;
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        if (s == 0u) {
            imgs[s] = {b.default_sampler, in_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        } else if (s == 1u) {
            imgs[s] = {lut_samp, b.gamma_lut_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        } else {
            imgs[s] = {b.default_sampler, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        }
    }
    VkDescriptorImageInfo lrs[5]{};
    for (uint32_t i = 0; i < 5u; ++i) {
        lrs[i] = {VK_NULL_HANDLE, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkWriteDescriptorSet writes[4]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, kMaxSamplers,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, imgs, nullptr, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 5,
                 VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, lrs, nullptr, nullptr};
    b.vk.pfn_vkUpdateDescriptorSets(b.device, 4, writes, 0, nullptr);

    const float dw = static_cast<float>(b.gamma_out_rt.width);
    const float dh = static_cast<float>(b.gamma_out_rt.height);
    const VkViewport vp{0.0f, dh, dw, -dh, 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {b.gamma_out_rt.width, b.gamma_out_rt.height}};
    const uint32_t pass_id = (++b.pass_id_counter) & 0xFFu;
    const uint32_t bcr_rt_mask = 1u | (1u << 30);
    const uint32_t pre_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t pre_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) | (pass_id << 8) | 0u;
    const uint32_t post_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t post_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) | (pass_id << 8) | 1u;

    if (enc) {
        EncBeginRenderingPayload br{};
        br.frame_idx = b.cur_frame;
        br.rw = b.gamma_out_rt.width;
        br.rh = b.gamma_out_rt.height;
        br.rt_count = 1u;
        br.clear_color = clear_gamma_out ? 1 : 0;
        br.color_view_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.gamma_out_rt.view));
        br.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
        br.bcr_slot_idx = pre_slot;
        br.bcr_frame_stage = pre_fs;
        br.bcr_pass_rt_mask = bcr_rt_mask;
        br.bcr_vs_hash32 = 1u;
        enc_push_and_wake(b, ENC_OP_BEGIN_RENDERING, &br, sizeof(br));

        EncDrawPayload pkt{};
        pkt.frame_idx = b.cur_frame;
        pkt.pipe_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pipe));
        pkt.vp = vp;
        pkt.scissor = sc;
        pkt.sets_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[0]));
        pkt.sets_u64[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[1]));
        pkt.sets_u64[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[2]));
        pkt.dyn_offs[0] = ub_off;
        pkt.dyn_offs[1] = ub_off;
        pkt.vcnt = 3u;
        pkt.stencil_compare_mask = 0xFFu;
        pkt.stencil_write_mask = 0xFFu;
        enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));

        EncEndRenderingPayload er{};
        er.frame_idx = b.cur_frame;
        er.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
        er.bcr_slot_idx = post_slot;
        er.bcr_frame_stage = post_fs;
        er.bcr_pass_rt_mask = bcr_rt_mask;
        er.bcr_vs_hash32 = 1u;
        er.bcr_ps_or_draws = 0xBEEF0005u;
        enc_push_and_wake(b, ENC_OP_END_RENDERING, &er, sizeof(er));
    } else {
        if (b.breadcrumb_mode > 0) {
            emit_breadcrumb_fill(b, cmd, pre_slot, pre_fs, bcr_rt_mask, 1u, 0u);
        }
        VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color_att.imageView = b.gamma_out_rt.view;
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = clear_gamma_out ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        color_att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = sc;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color_att;
        b.vk.pfn_vkCmdBeginRendering(cmd, &ri);

        dw8_vk_push_constants_t zero_pc{};
        const float zero_bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        uint32_t dyn_offs[2] = {ub_off, ub_off};
        b.vk.pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        b.vk.pfn_vkCmdSetViewport(cmd, 0, 1, &vp);
        b.vk.pfn_vkCmdSetScissor(cmd, 0, 1, &sc);
        if (b.vk.pfn_vkCmdSetDepthBias) b.vk.pfn_vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
        if (b.vk.pfn_vkCmdSetStencilReference) b.vk.pfn_vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
        if (b.vk.pfn_vkCmdSetBlendConstants) b.vk.pfn_vkCmdSetBlendConstants(cmd, zero_bc);
        if (b.vk.pfn_vkCmdSetStencilCompareMask) b.vk.pfn_vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
        if (b.vk.pfn_vkCmdSetStencilWriteMask) b.vk.pfn_vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
        b.vk.pfn_vkCmdPushConstants(cmd, b.pipeline_layout,
                                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                    0, sizeof(dw8_vk_push_constants_t), &zero_pc);
        b.vk.pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        b.pipeline_layout, 0, 3, sets, 2, dyn_offs);
        b.vk.pfn_vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        b.vk.pfn_vkCmdEndRendering(cmd);
        if (b.breadcrumb_mode > 0) {
            emit_breadcrumb_fill(b, cmd, post_slot, post_fs, bcr_rt_mask, 1u, 0xBEEF0005u);
        }
    }
    return true;
}

static void resolve_scene_to_composite(AdrenoBackend &b, VkCommandBuffer cmd) {
    if (b.scene_rt.image == VK_NULL_HANDLE || b.composite_rt.image == VK_NULL_HANDLE) return;
    if (b.scene_rt.layout == VK_IMAGE_LAYOUT_UNDEFINED) return;

    const bool is_upscale = (b.scene_rt.width != b.composite_rt.width) ||
                            (b.scene_rt.height != b.composite_rt.height);
    const float cas_sharp = get_cas_sharpness();
    const float cr_sharp = get_spatial_cr_cas_sharpness();

    /* Phase A resolve selection:
     *   - DRS 1..4 (scene != out): pure FP32 SPATIAL_CR_CAS (0xBEEF0004ULL)
     *   - DRS 0 with cas_sharp > 1e-4: CAS (0xBEEF0003ULL)
     *   - DRS 0 with cas_sharp <= 1e-4: bit-exact Blit copy (SSIM=1.000, PSNR=inf dB)
     *   - Legacy SGSR2 (0xBEEF0002ULL) is SEALED (never selected). */
    VkPipeline cr_pipe  = (is_upscale && b.builtin_ps_spatial_cr_cas != VK_NULL_HANDLE)
                              ? get_or_build_spatial_cr_cas_pso(b) : VK_NULL_HANDLE;
    VkPipeline cas_pipe = (!is_upscale && cas_sharp > 0.0001f && b.builtin_ps_cas != VK_NULL_HANDLE)
                              ? get_or_build_cas_pso(b) : VK_NULL_HANDLE;
    VkPipeline fs_pipe  = (cr_pipe != VK_NULL_HANDLE) ? cr_pipe : cas_pipe;
    (void)get_or_build_sgsr2_pso;

    if (fs_pipe != VK_NULL_HANDLE) {
        const bool enc = b.enc_running.load(std::memory_order_acquire);

        transition_image_barrier(b, cmd, b.scene_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.scene_rt.layout,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        b.scene_rt.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        /* Widened entry barrier covers prior transfer/blit/color writes on composite_rt */
        transition_image_barrier(b, cmd, b.composite_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.composite_rt.layout,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        b.composite_rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        const uint32_t pass_id = (++b.pass_id_counter) & 0xFFu;
        const uint32_t bcr_rt_mask = 1u | (1u << 30); /* RT0 only, no depth, resolve/composite pass */
        const uint32_t pre_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
        const uint32_t pre_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) | (pass_id << 8) | 0u;
        const uint32_t res_ps_h32 = (cr_pipe != VK_NULL_HANDLE) ? 0xBEEF0004u : 0xBEEF0003u;

        uint8_t fs_ubo[4448]{};
        float *uc = reinterpret_cast<float *>(fs_ubo);
        const float sw = static_cast<float>(std::max(b.scene_rt.width, 1u));
        const float sh = static_cast<float>(std::max(b.scene_rt.height, 1u));
        const float dw = static_cast<float>(std::max(b.composite_rt.width, 1u));
        const float dh = static_cast<float>(std::max(b.composite_rt.height, 1u));
        if (cr_pipe != VK_NULL_HANDLE) {
            /* SPATIAL_CR_CAS 3xvec4=48B (uc[10] MUST remain 0.0f) */
            uc[0]  = 1.0f / sw; uc[1]  = 1.0f / sh; uc[2]  = sw;   uc[3]  = sh;   /* c0 */
            uc[4]  = cr_sharp;  uc[5]  = 0.0f;      uc[6]  = dw;   uc[7]  = dh;   /* c1 */
            uc[8]  = is_upscale ? 1.0f : 0.0f;      uc[9]  = 0.0f; uc[10] = 0.0f; uc[11] = 1.0f; /* c2 */
        } else {
            /* CAS c0 = {inv_w, inv_h, sharpness, 0.0f} */
            uc[0] = 1.0f / sw; uc[1] = 1.0f / sh; uc[2] = cas_sharp; uc[3] = 0.0f;
        }
        VkBuffer ub_buf = VK_NULL_HANDLE;
        uint32_t ub_off = alloc_frame_ubo_slice(b, fs_ubo, 4448u, &ub_buf);

        VkDescriptorSetLayout layouts[3] = {b.set0_ubo_layout, b.set1_samp_layout, b.set2_local_layout};
        VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        bool desc_ok = alloc_frame_desc_sets(b, layouts, sets) && (sets[0] != VK_NULL_HANDLE);
        if (desc_ok) {
            VkDescriptorBufferInfo ubi{ub_buf, 0, 4448u};
            VkDescriptorImageInfo imgs[kMaxSamplers]{};
            for (uint32_t s = 0; s < kMaxSamplers; ++s) {
                VkImageView iv = (s == 0u) ? b.scene_rt.view : b.dummy_white_tex.view;
                imgs[s] = {b.default_sampler, iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            VkDescriptorImageInfo lrs[5]{};
            const VkImageView lr0_view = b.has_local_read ? b.scene_rt.view : b.dummy_white_tex.view;
            for (uint32_t i = 0; i < 5u; ++i) {
                lrs[i] = {VK_NULL_HANDLE, (i == 0u) ? lr0_view : b.dummy_white_tex.view,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            VkWriteDescriptorSet writes[4]{};
            writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
            writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
            writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, kMaxSamplers,
                         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, imgs, nullptr, nullptr};
            writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 5,
                         VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, lrs, nullptr, nullptr};
            b.vk.pfn_vkUpdateDescriptorSets(b.device, 4, writes, 0, nullptr);
        }

        const VkViewport vp{0.0f, dh, dw, -dh, 0.0f, 1.0f};
        const VkRect2D sc{{0, 0}, {b.composite_rt.width, b.composite_rt.height}};
        const uint32_t post_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
        const uint32_t post_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) | (pass_id << 8) | 1u;

        if (enc) {
            /* ZERO depth attachment bound, ZERO depth_dc/dram_bw_saved_bytes increments */
            EncBeginRenderingPayload br{};
            br.frame_idx = b.cur_frame;
            br.rw = b.composite_rt.width;
            br.rh = b.composite_rt.height;
            br.rt_count = 1u;
            br.clear_color = 0;
            br.clear_depth = 0;
            br.discard_depth_store = 0;
            br.color_view_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.composite_rt.view));
            br.depth_view_u64 = 0ULL;
            br.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
            br.bcr_slot_idx = pre_slot;
            br.bcr_frame_stage = pre_fs;
            br.bcr_pass_rt_mask = bcr_rt_mask;
            br.bcr_vs_hash32 = 1u;
            enc_push_and_wake(b, ENC_OP_BEGIN_RENDERING, &br, sizeof(br));

            if (desc_ok) {
                EncDrawPayload pkt{};
                pkt.frame_idx = b.cur_frame;
                pkt.pipe_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fs_pipe));
                pkt.vp = vp;
                pkt.scissor = sc;
                pkt.sets_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[0]));
                pkt.sets_u64[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[1]));
                pkt.sets_u64[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sets[2]));
                pkt.dyn_offs[0] = ub_off;
                pkt.dyn_offs[1] = ub_off;
                pkt.vcnt = 3u;
                pkt.stencil_compare_mask = 0xFFu;
                pkt.stencil_write_mask = 0xFFu;
                enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));
            }

            EncEndRenderingPayload er{};
            er.frame_idx = b.cur_frame;
            er.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
            er.bcr_slot_idx = post_slot;
            er.bcr_frame_stage = post_fs;
            er.bcr_pass_rt_mask = bcr_rt_mask;
            er.bcr_vs_hash32 = 1u;
            er.bcr_ps_or_draws = res_ps_h32;
            enc_push_and_wake(b, ENC_OP_END_RENDERING, &er, sizeof(er));
        } else {
            /* Direct path unified with async path: full dynamic state, zero depth attachment */
            if (b.breadcrumb_mode > 0) {
                emit_breadcrumb_fill(b, cmd, pre_slot, pre_fs, bcr_rt_mask, 1u, 0u);
            }
            VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            color_att.imageView = b.composite_rt.view;
            color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = sc;
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &color_att;
            ri.pDepthAttachment = nullptr;
            ri.pStencilAttachment = nullptr;
            b.vk.pfn_vkCmdBeginRendering(cmd, &ri);

            if (desc_ok) {
                dw8_vk_push_constants_t zero_pc{};
                uint32_t dyn_offs[2] = {ub_off, ub_off};
                b.vk.pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fs_pipe);
                b.vk.pfn_vkCmdSetViewport(cmd, 0, 1, &vp);
                b.vk.pfn_vkCmdSetScissor(cmd, 0, 1, &sc);
                if (b.vk.pfn_vkCmdSetDepthBias) {
                    b.vk.pfn_vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
                }
                if (b.vk.pfn_vkCmdSetStencilReference) {
                    b.vk.pfn_vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
                }
                const float zero_bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (b.vk.pfn_vkCmdSetBlendConstants) b.vk.pfn_vkCmdSetBlendConstants(cmd, zero_bc);
                if (b.vk.pfn_vkCmdSetStencilCompareMask) {
                    b.vk.pfn_vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
                }
                if (b.vk.pfn_vkCmdSetStencilWriteMask) {
                    b.vk.pfn_vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
                }
                b.vk.pfn_vkCmdPushConstants(cmd, b.pipeline_layout,
                                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                            0, sizeof(dw8_vk_push_constants_t), &zero_pc);
                b.vk.pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                b.pipeline_layout, 0, 3, sets, 2, dyn_offs);
                b.vk.pfn_vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
            }

            b.vk.pfn_vkCmdEndRendering(cmd);
            if (b.breadcrumb_mode > 0) {
                emit_breadcrumb_fill(b, cmd, post_slot, post_fs, bcr_rt_mask, 1u, res_ps_h32);
            }
        }

        b.scene_rt.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.composite_rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.composite_touched_this_frame = 1;
        return;
    }

    transition_image_barrier(b, cmd, b.scene_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.scene_rt.layout,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    b.scene_rt.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    transition_image_barrier(b, cmd, b.composite_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.composite_rt.layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    b.composite_rt.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    if (b.enc_running.load(std::memory_order_acquire)) {
        EncBlitImagePayload bp{};
        bp.frame_idx = b.cur_frame;
        bp.sw = static_cast<int32_t>(b.scene_rt.width);
        bp.sh = static_cast<int32_t>(b.scene_rt.height);
        bp.dw = static_cast<int32_t>(b.composite_rt.width);
        bp.dh = static_cast<int32_t>(b.composite_rt.height);
        bp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        bp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        bp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.scene_rt.image));
        bp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.composite_rt.image));
        enc_push_and_wake(b, ENC_OP_BLIT_IMAGE, &bp, sizeof(bp));
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(b.scene_rt.width), static_cast<int32_t>(b.scene_rt.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(b.composite_rt.width), static_cast<int32_t>(b.composite_rt.height), 1};
        b.vk.pfn_vkCmdBlitImage(cmd, b.scene_rt.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                b.composite_rt.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                1, &blit, VK_FILTER_LINEAR);
    }

    /* Transition scene_rt to SHADER_READ_ONLY_OPTIMAL so Set 2 local-read binds a valid read view */
    transition_image_barrier(b, cmd, b.scene_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.scene_rt.layout,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    b.scene_rt.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.composite_rt.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.composite_touched_this_frame = 1;
}

static void ensure_sampled_textures_readable(AdrenoBackend &b) {
    /* Transition offscreen RT/depth textures bound on Set 1 to SHADER_READ_ONLY_OPTIMAL,
     * and lazily snapshot any INTZ/depth buffer simultaneously bound as active DepthStencilSurface. */
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        uint32_t tid = b.bound_tex[s];
        if (tid == 0) continue;
        bool is_active_rt = false;
        for (uint32_t rti = 0; rti < kMaxRenderTargets && !is_active_rt; ++rti) {
            if (tid == b.bound_rt[rti]) is_active_rt = true;
        }
        if (tid == b.bound_ds && b.bound_ds != kNullSurfaceId) {
            auto it = b.textures.find(tid);
            if (it != b.textures.end() && it->second.is_depth) {
                ensure_depth_snapshot_ready(b, it->second);
            }
            continue;
        }
        if (is_active_rt) {
            if (tid != 0u && tid != kNullSurfaceId && ops_env_default_on("DW8_VK_RT_SNAPSHOT")) {
                auto it = b.textures.find(tid);
                if (it != b.textures.end() && !it->second.is_depth) {
                    ensure_color_rt_snapshot_ready(b, it->second);
                }
            }
            continue;
        }
        auto it = b.textures.find(tid);
        if (it == b.textures.end() || it->second.image == VK_NULL_HANDLE) continue;
        TextureObj &t = it->second;
        if (t.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
            t.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
            t.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            end_rendering_if_active(b);
            VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
            VkImageAspectFlags asp = t.is_depth ? vk_depth_aspect_for_format(t.vk_fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
            VkPipelineStageFlags2 src_st = (t.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
                                               ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
                                               : (t.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                                      ? (VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT)
                                                      : VK_PIPELINE_STAGE_2_TRANSFER_BIT);
            VkAccessFlags2 src_ac = (t.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
                                        ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                        : (t.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                               ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                               : VK_ACCESS_2_TRANSFER_WRITE_BIT);
            transition_image_barrier(b, cmd, t.image, asp, t.layout,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     src_st, src_ac,
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT);
            t.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
    }
}

void ensure_rendering_started(AdrenoBackend &b, const PassEntryClearInfo *entry_clear) {
    TextureObj *rt = active_color_target(b);
    TextureObj *ds = active_depth_target(b);
    if (!rt && !ds) return;

    /* Collect up to 4 active MRT color targets */
    TextureObj *rts[kMaxRenderTargets] = {rt, nullptr, nullptr, nullptr};
    uint32_t rt_count = rt ? 1u : 0u;
    if (rt && b.bound_rt[0] != 0) {
        for (uint32_t i = 1; i < kMaxRenderTargets; ++i) {
            if (b.bound_rt[i] != 0 && b.bound_rt[i] != kNullSurfaceId) {
                auto it = b.textures.find(b.bound_rt[i]);
                if (it != b.textures.end() && it->second.image != VK_NULL_HANDLE &&
                    it->second.width == rt->width && it->second.height == rt->height) {
                    rts[rt_count++] = &it->second;
                }
            }
        }
    }

    const bool use_srgb_rt = (rt != nullptr) && (b.render_states[194] != 0u) && (rt->view_srgb != VK_NULL_HANDLE);
    VkImageView cviews[4] = {};
    for (uint32_t i = 0; i < rt_count; ++i) {
        cviews[i] = (i == 0 && use_srgb_rt) ? rts[i]->view_srgb : rts[i]->view;
    }
    const uint32_t rw = (rt && ds) ? std::min(rt->width, ds->width) : (rt ? rt->width : ds->width);
    const uint32_t rh = (rt && ds) ? std::min(rt->height, ds->height) : (rt ? rt->height : ds->height);
    const uint64_t cv0_u64 = (rt_count > 0u) ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cviews[0])) : 0ULL;
    const uint64_t dv_u64  = ds ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ds->view)) : 0ULL;

    /* TBDR RenderPass Coalescing: stay inside the open pass when RT/DS/dims/sRGB match identically */
    if (b.rendering_active) {
        bool same_pass = (b.active_pass_rt_count == rt_count) &&
                         (b.active_pass_rw == rw) &&
                         (b.active_pass_rh == rh) &&
                         (b.active_pass_ds == b.bound_ds) &&
                         (b.active_pass_color_view0 == cv0_u64) &&
                         (b.active_pass_depth_view == dv_u64) &&
                         (b.cur_render_srgb == (use_srgb_rt ? 1 : 0));
        for (uint32_t i = 0; i < kMaxRenderTargets && same_pass; ++i) {
            if (b.active_pass_rt[i] != b.bound_rt[i]) same_pass = false;
        }
        if (same_pass) return;
        end_rendering_if_active(b);
    }

    VkCommandBuffer cmd = ensure_frame_cmd_begun(b);

    /* If transitioning into composite_rt mid-frame after 3D/clear touched scene_rt, copy/upscale/CAS scene_rt -> composite_rt */
    bool force_clear_rt = false;
    if (rt == &b.composite_rt && !b.composite_touched_this_frame) {
        if (b.scene_touched_this_frame && b.scene_rt.image != VK_NULL_HANDLE) {
            resolve_scene_to_composite(b, cmd);
        } else if (rt->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            force_clear_rt = true;
        }
    } else if (rt && rt->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        force_clear_rt = true;
    }

    if (rt == &b.scene_rt) b.scene_touched_this_frame = 1;
    if (rt == &b.composite_rt) b.composite_touched_this_frame = 1;

    const bool do_clear_rt = force_clear_rt || (entry_clear != nullptr && entry_clear->clear_color && rt_count > 0u);
    float eff_clear_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (entry_clear != nullptr && entry_clear->clear_color) {
        for (uint32_t c = 0; c < 4u; ++c) eff_clear_rgba[c] = entry_clear->color_rgba[c];
    }

    for (uint32_t i = 0; i < rt_count; ++i) {
        transition_image_barrier(b, cmd, rts[i]->image, VK_IMAGE_ASPECT_COLOR_BIT, rts[i]->layout,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        rts[i]->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (do_clear_rt) {
            mark_color_rt_dirty_rect(*rts[i], 0, 0,
                                     static_cast<int32_t>(rts[i]->width),
                                     static_cast<int32_t>(rts[i]->height));
        }
    }

    bool force_clear_ds = false;
    uint8_t disc_ds = 0u;
    const bool ds_has_stencil = (ds != nullptr) && vk_format_has_stencil(ds->vk_fmt);
    if (ds) {
        force_clear_ds = (ds->layout == VK_IMAGE_LAYOUT_UNDEFINED);
        transition_image_barrier(b, cmd, ds->image,
                                 vk_depth_aspect_for_format(ds->vk_fmt), ds->layout,
                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                                 VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
        ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (force_clear_ds || (entry_clear != nullptr && entry_clear->clear_depth)) {
            ds->depth_copy_dirty = 1;
        }
        disc_ds = is_transient_depth_ds(b, ds) ? 1u : 0u;
    }
    const bool do_clear_depth = (ds != nullptr) && (force_clear_ds || (entry_clear != nullptr && entry_clear->clear_depth));
    const bool do_clear_stencil = ds_has_stencil && (force_clear_ds || (entry_clear != nullptr && entry_clear->clear_stencil));
    const float eff_clear_z = (entry_clear != nullptr && entry_clear->clear_depth) ? entry_clear->depth_val : 1.0f;
    const uint32_t eff_clear_s = (entry_clear != nullptr && entry_clear->clear_stencil) ? entry_clear->stencil_val : 0u;
    const bool bisect_active = bisect_is_target_frame(b);
    if (bisect_active) {
        /* Force depth writeback on bisect target frame so TBDR retains real depth values */
        disc_ds = 0u;
    }

    b.cur_render_srgb = use_srgb_rt ? 1 : 0;
    for (uint32_t i = 0; i < kMaxRenderTargets; ++i) b.active_pass_rt[i] = b.bound_rt[i];
    b.active_pass_ds = b.bound_ds;
    b.active_pass_rt_count = rt_count;
    b.active_pass_rw = rw;
    b.active_pass_rh = rh;
    b.active_pass_color_view0 = cv0_u64;
    b.active_pass_depth_view = dv_u64;

    const uint32_t pass_id = (++b.pass_id_counter) & 0xFFu;
    const uint32_t rt_mask = ((rt_count > 0u) ? ((1u << rt_count) - 1u) : 0u) |
                             (ds ? (1u << 31) : 0u) |
                             (rhi_cbs().is_ui_pass() ? (1u << 30) : 0u);
    b.active_pass_bcr_rt_mask = rt_mask;
    b.active_pass_draw_count = 0u;
    b.active_pass_last_vs_h32 = 0u;
    b.active_pass_last_ps_h32 = 0u;
    const uint32_t pre_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t pre_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) | (pass_id << 8) | 0u;

    if (b.enc_running.load(std::memory_order_acquire)) {
        EncBeginRenderingPayload br{};
        br.frame_idx = b.cur_frame;
        br.rw = rw;
        br.rh = rh;
        br.rt_count = rt_count;
        br.clear_color = do_clear_rt ? 1 : 0;
        br.clear_depth = do_clear_depth ? 1 : 0;
        br.clear_stencil = do_clear_stencil ? 1u : 0u;
        for (uint32_t c = 0; c < 4u; ++c) br.clear_rgba[c] = eff_clear_rgba[c];
        br.clear_z = eff_clear_z;
        br.clear_s = eff_clear_s;
        br.discard_depth_store = disc_ds;
        br.has_stencil = ds_has_stencil ? 1u : 0u;
        for (uint32_t i = 0; i < rt_count; ++i) {
            br.color_view_u64[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cviews[i]));
        }
        br.depth_view_u64 = dv_u64;
        br.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
        br.bcr_slot_idx = pre_slot;
        br.bcr_frame_stage = pre_fs;
        br.bcr_pass_rt_mask = rt_mask;
        br.bcr_vs_hash32 = 0u;
        enc_push_and_wake(b, ENC_OP_BEGIN_RENDERING, &br, sizeof(br));
        if (disc_ds) {
            b.telemetry.transient_depth_dont_care_passes++;
            b.telemetry.dram_bw_saved_bytes += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh) * 4ULL;
        }
        if (bisect_active) {
            bisect_on_pass_begin(b, rt, ds, rt_count, rw, rh, use_srgb_rt, do_clear_rt, do_clear_depth);
        }
        b.rendering_active = 1;
        return;
    }

    if (b.breadcrumb_mode > 0) {
        emit_breadcrumb_fill(b, cmd, pre_slot, pre_fs, rt_mask, 0u, 0u);
    }

    VkRenderingAttachmentInfo color_atts[4]{};
    for (uint32_t i = 0; i < rt_count; ++i) {
        color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_atts[i].imageView = cviews[i];
        color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_atts[i].loadOp = do_clear_rt ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (do_clear_rt) {
            for (uint32_t c = 0; c < 4u; ++c) {
                color_atts[i].clearValue.color.float32[c] = eff_clear_rgba[c];
            }
        }
    }

    VkRenderingAttachmentInfo depth_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo stencil_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (ds) {
        depth_att.imageView = ds->view;
        depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_att.loadOp = do_clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth_att.clearValue.depthStencil = {eff_clear_z, eff_clear_s};
        depth_att.storeOp = disc_ds ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        stencil_att = depth_att;
        stencil_att.loadOp = do_clear_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    }

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {rw, rh}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = rt_count;
    ri.pColorAttachments = rt_count ? color_atts : nullptr;
    ri.pDepthAttachment = ds ? &depth_att : nullptr;
    ri.pStencilAttachment = (ds && ds_has_stencil) ? &stencil_att : nullptr;
    b.vk.pfn_vkCmdBeginRendering(cmd, &ri);
    if (disc_ds) {
        b.telemetry.transient_depth_dont_care_passes++;
        b.telemetry.dram_bw_saved_bytes += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh) * 4ULL;
    }
    if (bisect_active) {
        bisect_on_pass_begin(b, rt, ds, rt_count, rw, rh, use_srgb_rt, do_clear_rt, do_clear_depth);
    }
    b.rendering_active = 1;
}

void end_rendering_if_active(AdrenoBackend &b) {
    if (!b.rendering_active) return;
    const uint32_t post_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t post_fs = ((b.monotonic_frame_counter & 0xFFFFu) << 16) |
                             ((b.pass_id_counter & 0xFFu) << 8) | 1u;
    const uint32_t ps_or_draws = b.active_pass_last_ps_h32
                                     ? b.active_pass_last_ps_h32
                                     : (b.active_pass_draw_count | 0x80000000u);
    if (b.enc_running.load(std::memory_order_acquire)) {
        EncEndRenderingPayload er{};
        er.frame_idx = b.cur_frame;
        er.has_bcr = (b.breadcrumb_mode > 0) ? 1u : 0u;
        er.bcr_slot_idx = post_slot;
        er.bcr_frame_stage = post_fs;
        er.bcr_pass_rt_mask = b.active_pass_bcr_rt_mask;
        er.bcr_vs_hash32 = b.active_pass_last_vs_h32;
        er.bcr_ps_or_draws = ps_or_draws;
        enc_push_and_wake(b, ENC_OP_END_RENDERING, &er, sizeof(er));
    } else {
        FrameSync &fs = b.frames[b.cur_frame];
        b.vk.pfn_vkCmdEndRendering(fs.cmd);
        if (b.breadcrumb_mode > 0) {
            emit_breadcrumb_fill(b, fs.cmd, post_slot, post_fs, b.active_pass_bcr_rt_mask,
                                 b.active_pass_last_vs_h32, ps_or_draws);
        }
    }
    b.rendering_active = 0;
    if (bisect_is_target_frame(b)) {
        bisect_on_pass_end(b);
    }
}

uint32_t alloc_frame_ubo_slice(AdrenoBackend &b, const void *data, uint32_t bytes, VkBuffer *out_buf) {
    FrameSync &fs = b.frames[b.cur_frame];
    const uint32_t align = static_cast<uint32_t>(
        std::max<VkDeviceSize>(64u, b.phys_props.limits.minUniformBufferOffsetAlignment));
    uint32_t off = (fs.dyn_ubo_cursor + align - 1u) & ~(align - 1u);
    if (off + bytes <= fs.dyn_ubo_cap && fs.dyn_ubo_ptr && fs.dyn_ubo_buf != VK_NULL_HANDLE) {
        if (data && bytes > 0) std::memcpy(fs.dyn_ubo_ptr + off, data, bytes);
        fs.dyn_ubo_cursor = off + bytes;
        if (out_buf) *out_buf = fs.dyn_ubo_buf;
        return off;
    }
    for (OverflowDynBuf &ob : fs.overflow_ubos) {
        uint32_t o2 = (ob.cursor + align - 1u) & ~(align - 1u);
        if (o2 + bytes <= ob.cap && ob.ptr && ob.buf != VK_NULL_HANDLE) {
            if (data && bytes > 0) std::memcpy(ob.ptr + o2, data, bytes);
            ob.cursor = o2 + bytes;
            if (out_buf) *out_buf = ob.buf;
            return o2;
        }
    }
    OverflowDynBuf nob{};
    nob.cap = std::max<uint32_t>(fs.dyn_ubo_cap, (bytes + 65535u) & ~65535u);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = nob.cap;
    bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &nob.buf) == VK_SUCCESS) {
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetBufferMemoryRequirements(b.device, nob.buf, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type_exact(
            mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &nob.mem) == VK_SUCCESS &&
            b.vk.pfn_vkBindBufferMemory(b.device, nob.buf, nob.mem, 0) == VK_SUCCESS &&
            b.vk.pfn_vkMapMemory(b.device, nob.mem, 0, nob.cap, 0, reinterpret_cast<void **>(&nob.ptr)) == VK_SUCCESS &&
            nob.ptr) {
            if (data && bytes > 0) std::memcpy(nob.ptr, data, bytes);
            nob.cursor = bytes;
            fs.overflow_ubos.push_back(nob);
            if (out_buf) *out_buf = nob.buf;
            return 0u;
        }
        if (nob.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, nob.buf, nullptr);
        if (nob.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, nob.mem, nullptr);
    }
    if (out_buf) *out_buf = fs.dyn_ubo_buf;
    return 0u;
}

static inline bool is_d3d_identity_opaque_blend(uint32_t src_b, uint32_t dst_b, uint32_t bop,
                                                bool sep_a, uint32_t src_a, uint32_t dst_a, uint32_t bop_a) {
    const uint32_t eff_sb = src_b ? src_b : 2u; /* ONE */
    const uint32_t eff_db = dst_b ? dst_b : 1u; /* ZERO */
    const uint32_t eff_op = bop   ? bop   : 1u; /* ADD */
    const bool rgb_id = (eff_sb == 2u && eff_db == 1u && (eff_op == 1u || eff_op == 2u));
    if (!rgb_id) return false;
    if (!sep_a) return true;
    const uint32_t eff_sa = src_a ? src_a : 2u;
    const uint32_t eff_da = dst_a ? dst_a : 1u;
    const uint32_t eff_oa = bop_a ? bop_a : 1u;
    return (eff_sa == 2u && eff_da == 1u && (eff_oa == 1u || eff_oa == 2u));
}

VkPipeline compile_graphics_pipeline_lockfree(const VkDispatch &vk,
                                              VkDevice device,
                                              VkPipelineLayout pipeline_layout,
                                              VkPipelineCache target_cache,
                                              const PsoKey &key,
                                              VkShaderModule vs_mod,
                                              VkShaderModule ps_mod,
                                              const std::vector<VertexAttrDesc> &attrs) {
    if (device == VK_NULL_HANDLE || pipeline_layout == VK_NULL_HANDLE ||
        !vk.pfn_vkCreateGraphicsPipelines ||
        vs_mod == VK_NULL_HANDLE || ps_mod == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = ps_mod;
    stages[1].pName = "main";

    std::vector<VkVertexInputBindingDescription> vibs;
    std::vector<VkVertexInputAttributeDescription> vias;
    uint32_t stream_stride[5] = {};
    uint32_t stream_used = 0u;
    for (const auto &a : attrs) {
        if (a.stream < 5u) {
            stream_used |= (1u << a.stream);
            if (a.stream < 4u && a.stride > stream_stride[a.stream]) stream_stride[a.stream] = a.stride;
        }
        const VkFormat eff_fmt = (a.format == VK_FORMAT_R8G8B8A8_USCALED)
                                     ? VK_FORMAT_R8G8B8A8_UNORM
                                     : a.format;
        vias.push_back({a.location, a.stream, eff_fmt, a.offset});
    }
    const uint32_t inst_stream_mask = (key.depth_stencil_key >> 24) & 0xFu;
    for (uint32_t st = 0; st < 4u; ++st) {
        if ((stream_used >> st) & 1u) {
            const VkVertexInputRate rate = ((inst_stream_mask >> st) & 1u)
                                               ? VK_VERTEX_INPUT_RATE_INSTANCE
                                               : VK_VERTEX_INPUT_RATE_VERTEX;
            vibs.push_back({st, stream_stride[st] ? stream_stride[st] : 32u, rate});
        }
    }
    if ((stream_used >> 4u) & 1u) {
        vibs.push_back({4u, 0u, VK_VERTEX_INPUT_RATE_VERTEX});
    }

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = static_cast<uint32_t>(vibs.size());
    vi.pVertexBindingDescriptions = vibs.empty() ? nullptr : vibs.data();
    vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(vias.size());
    vi.pVertexAttributeDescriptions = vias.empty() ? nullptr : vias.data();

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = static_cast<VkPrimitiveTopology>(key.prim_topology);

    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = static_cast<VkCullModeFlags>(key.cull_mode);
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable = (((key._pad >> 29) & 1u) &&
                          ops_env_float("DW8_VK_DEPTH_BIAS_SCALE", 1.0f) != 0.0f)
                             ? VK_TRUE
                             : VK_FALSE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    const bool zen = (key.depth_stencil_key & 1u) != 0u;
    const bool zwe = (key.depth_stencil_key & 2u) != 0u;
    const uint32_t zfn = (key.depth_stencil_key >> 2) & 0xFu;
    const bool sten_en = ((key._pad >> 12) & 1u) != 0u;
    const uint32_t sten_fn = (key._pad >> 13) & 0xFu;
    const uint32_t sten_fail = (key._pad >> 17) & 0xFu;
    const uint32_t sten_zfail = (key._pad >> 21) & 0xFu;
    const uint32_t sten_pass = (key._pad >> 25) & 0xFu;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = zen ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = (zen && zwe) ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = d3d_cmp_to_vk(zfn ? zfn : 4u);
    dss.stencilTestEnable = sten_en ? VK_TRUE : VK_FALSE;
    VkStencilOpState st_op{};
    st_op.failOp = d3d_stencilop_to_vk(sten_fail);
    st_op.passOp = d3d_stencilop_to_vk(sten_pass);
    st_op.depthFailOp = d3d_stencilop_to_vk(sten_zfail);
    st_op.compareOp = d3d_cmp_to_vk(sten_fn ? sten_fn : 8u);
    st_op.compareMask = 0xFFu;
    st_op.writeMask = 0xFFu;
    st_op.reference = 0u;
    dss.front = st_op;
    /* Two-sided stencil 17 bits packed in frozen 64B "D8V2" PsoKey::depth_stencil_key[6..22] (0 = single-sided) */
    const bool two_sided = sten_en && (((key.depth_stencil_key >> 6) & 1u) != 0u) &&
                           ops_env_default_on("DW8_VK_TWOSIDED_STENCIL");
    if (two_sided) {
        const uint32_t back_fn    = (key.depth_stencil_key >> 7)  & 0xFu;
        const uint32_t back_fail  = (key.depth_stencil_key >> 11) & 0xFu;
        const uint32_t back_zfail = (key.depth_stencil_key >> 15) & 0xFu;
        const uint32_t back_pass  = (key.depth_stencil_key >> 19) & 0xFu;
        VkStencilOpState back_op{};
        back_op.failOp      = d3d_stencilop_to_vk(back_fail);
        back_op.depthFailOp = d3d_stencilop_to_vk(back_zfail);
        back_op.passOp      = d3d_stencilop_to_vk(back_pass);
        back_op.compareOp   = d3d_cmp_to_vk(back_fn ? back_fn : 8u);
        back_op.compareMask = 0xFFu;
        back_op.writeMask   = 0xFFu;
        back_op.reference   = 0u;
        dss.back = back_op;
    } else {
        dss.back = st_op;
    }

    const uint32_t bk = key.blend_key;
    const bool blend_en = (bk & 1u) != 0u;
    uint32_t src_b = (bk >> 1) & 0xFu;
    uint32_t dst_b = (bk >> 5) & 0xFu;
    resolve_d3d_both_blend_pair(src_b, dst_b);
    const uint32_t bop   = (bk >> 9) & 0x7u;
    const bool sep_a     = ((bk >> 12) & 1u) != 0u;
    uint32_t src_a = (bk >> 13) & 0xFu;
    uint32_t dst_a = (bk >> 17) & 0xFu;
    if (sep_a) resolve_d3d_both_blend_pair(src_a, dst_a);
    const uint32_t bop_a = (bk >> 21) & 0x7u;
    const uint32_t cwm0  = (bk >> 24) & 0xFu;

    const uint32_t rt_cnt = std::min<uint32_t>(key.rt_count, 4u);
    VkPipelineColorBlendAttachmentState cbas[4]{};
    VkFormat col_fmts[4]{};
    if (rt_cnt > 0u) {
        col_fmts[0] = static_cast<VkFormat>(key.color_format);
        for (uint32_t i = 1; i < rt_cnt; ++i) {
            col_fmts[i] = key.color_formats_mrt[i - 1]
                              ? static_cast<VkFormat>(key.color_formats_mrt[i - 1])
                              : col_fmts[0];
        }
        for (uint32_t i = 0; i < rt_cnt; ++i) {
            const uint32_t cwm_i = (i == 0u) ? cwm0 : ((key._pad >> ((i - 1u) * 4u)) & 0xFu);
            /* Mesa Turnip tu_lrz.cc:49,1525 guard: never leave blendEnable=VK_TRUE on colorWriteMask==0
             * depth prepasses or identity (ONE, ZERO, ADD/SUB) opaque equations where depthWrite + blend
             * would spuriously disable Adreno 840 LRZ writes. */
            const bool identity_blend = is_d3d_identity_opaque_blend(src_b, dst_b, bop, sep_a, src_a, dst_a, bop_a);
            const bool allow_blend = blend_en && (cwm_i != 0u) && !identity_blend && !is_fp32_vk_format(col_fmts[i]);
            cbas[i].blendEnable = allow_blend ? VK_TRUE : VK_FALSE;
            cbas[i].srcColorBlendFactor = d3d_blend_to_vk(src_b ? src_b : 2u);
            cbas[i].dstColorBlendFactor = d3d_blend_to_vk(dst_b ? dst_b : 1u);
            cbas[i].colorBlendOp = d3d_blendop_to_vk(bop);
            cbas[i].srcAlphaBlendFactor = d3d_blend_to_vk((sep_a && src_a) ? src_a : (src_b ? src_b : 2u));
            cbas[i].dstAlphaBlendFactor = d3d_blend_to_vk((sep_a && dst_a) ? dst_a : (dst_b ? dst_b : 1u));
            cbas[i].alphaBlendOp = d3d_blendop_to_vk((sep_a && bop_a) ? bop_a : bop);
            cbas[i].colorWriteMask = static_cast<VkColorComponentFlags>(cwm_i);
        }
    }

    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = rt_cnt;
    cb.pAttachments = rt_cnt ? cbas : nullptr;

    VkDynamicState dyn_states[7] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
    };
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 7;
    ds.pDynamicStates = dyn_states;

    VkFormat ds_fmt = static_cast<VkFormat>(key.depth_format);
    VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rci.colorAttachmentCount = rt_cnt;
    rci.pColorAttachmentFormats = rt_cnt ? col_fmts : nullptr;
    rci.depthAttachmentFormat = ds_fmt;
    rci.stencilAttachmentFormat = vk_format_has_stencil(ds_fmt) ? ds_fmt : VK_FORMAT_UNDEFINED;

    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.pNext = &rci;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = pipeline_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult prc = vk.pfn_vkCreateGraphicsPipelines(device, target_cache, 1, &gpci, nullptr, &pipe);
    if (prc != VK_SUCCESS) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "DW8VK",
                            "vkCreateGraphicsPipelines FAILED rc=%d vs=0x%016llx ps=0x%016llx rt=%u cf=%u df=%u",
                            static_cast<int>(prc),
                            static_cast<unsigned long long>(key.vs_hash),
                            static_cast<unsigned long long>(key.ps_hash),
                            key.rt_count, key.color_format, key.depth_format);
#endif
        return VK_NULL_HANDLE;
    }
    return pipe;
}

static VkPipeline build_pipeline_from_attrs(AdrenoBackend &b, const PsoKey &key,
                                            VkShaderModule vs_mod, VkShaderModule ps_mod,
                                            const std::vector<VertexAttrDesc> &attrs) {
    VkPipeline pipe = compile_graphics_pipeline_lockfree(
        b.vk, b.device, b.pipeline_layout, b.pipeline_cache,
        key, vs_mod, ps_mod, attrs);
    if (pipe != VK_NULL_HANDLE) {
        b.pso_cache[key] = pipe;
        b.pso_attrs[key] = attrs;
    }
    return pipe;
}

VkPipeline get_or_build_pso_ex(AdrenoBackend &b, uint32_t prim_type, int use_builtin_hexdof,
                               int from_up, uint32_t up_stride, uint32_t *out_ffp_vs_flags) {
    if (out_ffp_vs_flags) *out_ffp_vs_flags = 0u;
    ShaderObj *vs = nullptr;
    ShaderObj *ps = nullptr;
    if (b.bound_vs != 0) {
        auto it = b.shaders.find(b.bound_vs);
        if (it != b.shaders.end() && it->second.module != VK_NULL_HANDLE) vs = &it->second;
    }
    if (b.bound_ps != 0) {
        auto it = b.shaders.find(b.bound_ps);
        if (it != b.shaders.end() && it->second.module != VK_NULL_HANDLE) ps = &it->second;
    }

    std::vector<RawVertexElem> raw_elems;
    uint32_t fvf_stride = 0u;
    uint32_t vdecl_content_hash = 0u;
    uint32_t used_streams_mask = 1u;
    bool has_vdecl = false;
    if (b.bound_vdecl != 0) {
        auto dit = b.vdecls.find(b.bound_vdecl);
        if (dit != b.vdecls.end() && !dit->second.raw_elems.empty()) {
            raw_elems = dit->second.raw_elems;
            vdecl_content_hash = dit->second.hash32;
            for (const auto &e : raw_elems) {
                if (e.stream < 4u) used_streams_mask |= (1u << e.stream);
            }
            has_vdecl = true;
        }
    }
    if (!has_vdecl && b.bound_fvf != 0) {
        build_fvf_elems(b.bound_fvf, raw_elems, fvf_stride);
    }

    const bool use_rhw_vs = (vs == nullptr || vs->module == VK_NULL_HANDLE) &&
                            (!raw_elems.empty() || from_up != 0 || (b.bound_fvf & 0x04u) != 0u);
    VkShaderModule vs_mod = (vs && vs->module != VK_NULL_HANDLE)
                                ? vs->module
                                : (use_rhw_vs ? b.builtin_vs_rhw : b.builtin_vs_quad);

    TextureObj *rt0 = active_color_target(b);
    TextureObj *ds0 = active_depth_target(b);
    const bool use_srgb_rt = (rt0 != nullptr) && (b.render_states[194] != 0u) && (rt0->view_srgb != VK_NULL_HANDLE);
    const uint32_t raw_af = b.render_states[15] ? (b.render_states[25] & DW8_VK_ALPHA_FUNC_MASK) : 0u;
    /* Canonicalize ALPHA_ALWAYS (8) -> ALPHA_DISABLED (0): identical pass-all semantics, 0 OpKill for LRZ */
    const uint32_t eff_af = (raw_af == DW8_VK_ALPHA_ALWAYS) ? DW8_VK_ALPHA_DISABLED : raw_af;
    const uint32_t ps_srgb_write = (b.render_states[194] != 0u && rt0 != nullptr &&
                                    rt0->vk_fmt == VK_FORMAT_B8G8R8A8_UNORM && rt0->view_srgb == VK_NULL_HANDLE)
                                       ? 1u
                                       : 0u;
    const uint32_t spec_bits = (eff_af & 0xFu) | (ps_srgb_write << 4);
    uint64_t sync_spec_us_this_call = 0ULL;

    auto specialize_ffp_ps_mod = [&](VkShaderModule &out_mod, uint64_t &out_hash) {
        if (b.builtin_ps_ffp == VK_NULL_HANDLE) {
            out_mod = b.builtin_ps_copy;
            out_hash = 2ULL;
            return;
        }
        if (spec_bits == 0u || !b.builtin_ps_ffp_respv) {
            out_mod = b.builtin_ps_ffp;
            out_hash = 4ULL;
            return;
        }
        auto fit = b.builtin_ps_ffp_spec_modules.find(spec_bits);
        if (fit != b.builtin_ps_ffp_spec_modules.end() && fit->second != VK_NULL_HANDLE) {
            out_mod = fit->second;
            out_hash = 4ULL ^ (static_cast<uint64_t>(spec_bits) * 0x9E3779B97F4A7C15ULL) ^ 0x46465053504543ULL;
            return;
        }
        const uint64_t t0 = monotonic_now_ns();
        std::vector<uint32_t> opt_spv;
        VkShaderModule smod = VK_NULL_HANDLE;
        if (specialize_respv_ps_words(*b.builtin_ps_ffp_respv, eff_af, ps_srgb_write, opt_spv) && !opt_spv.empty()) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = opt_spv.size() * sizeof(uint32_t);
            smci.pCode = opt_spv.data();
            if (b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &smod) != VK_SUCCESS) {
                smod = VK_NULL_HANDLE;
            }
        }
        const uint64_t dt_us = (monotonic_now_ns() - t0) / 1000ULL;
        if (b.in_pso_prewarm == 0) {
            sync_spec_us_this_call += dt_us;
            b.sync_spec_variants_compiled++;
            b.sync_spec_total_us += dt_us;
            if (dt_us > b.sync_spec_max_us) b.sync_spec_max_us = dt_us;
        }
        if (smod != VK_NULL_HANDLE) {
            b.builtin_ps_ffp_spec_modules[spec_bits] = smod;
            out_mod = smod;
            out_hash = 4ULL ^ (static_cast<uint64_t>(spec_bits) * 0x9E3779B97F4A7C15ULL) ^ 0x46465053504543ULL;
        } else {
            out_mod = b.builtin_ps_ffp;
            out_hash = 4ULL;
        }
    };

    VkShaderModule ps_mod = VK_NULL_HANDLE;
    uint64_t ps_key_hash = 2ULL;
    if (use_builtin_hexdof) {
        ps_mod = b.builtin_ps_hexdof;
        ps_key_hash = 0xBEEF0001ULL;
    } else if (ps && ps->module != VK_NULL_HANDLE) {
        const uint32_t vs_avail_mask = (vs && vs->module != VK_NULL_HANDLE)
                                           ? vs->vs_out_loc_mask
                                           : (use_rhw_vs ? 0x3Fu : 0x04u);
        const bool need_loc_trim = ((ps->ps_in_loc_mask & ~vs_avail_mask) != 0u) &&
                                   !ops_env_truthy("DW8_VK_DISABLE_P14_GUARD");
        if (!need_loc_trim && spec_bits == 0u) {
            ps_mod = ps->module;
            ps_key_hash = ps->hash64;
        } else {
            const uint32_t eff_loc_mask = need_loc_trim ? (ps->ps_in_loc_mask & vs_avail_mask) : 0xFFFFFFFFu;
            const uint64_t mod_key = (static_cast<uint64_t>(eff_loc_mask) << 8) | static_cast<uint64_t>(spec_bits);
            VkShaderModule spec_mod = VK_NULL_HANDLE;
            auto sit = ps->spec_ps_modules.find(mod_key);
            if (sit != ps->spec_ps_modules.end() && sit->second != VK_NULL_HANDLE) {
                spec_mod = sit->second;
            } else {
                const uint64_t t0 = monotonic_now_ns();
                std::shared_ptr<respv::Shader> base_respv;
                if (!need_loc_trim) {
                    if (!ps->parsed_respv && !ps->base_spv_words.empty()) {
                        auto pr = std::make_shared<respv::Shader>();
                        if (pr->parse(ps->base_spv_words.data(),
                                      ps->base_spv_words.size() * sizeof(uint32_t), false)) {
                            ps->parsed_respv = pr;
                        }
                    }
                    base_respv = ps->parsed_respv;
                } else {
                    auto trit = ps->trimmed_base_respv.find(eff_loc_mask);
                    if (trit != ps->trimmed_base_respv.end()) {
                        base_respv = trit->second;
                    } else if (!ps->bytecode.empty()) {
                        dw8_vk_spv_options_t topts = make_runtime_spv_options(nullptr);
                        topts.ps_allowed_loc_mask = vs_avail_mask;
                        dw8_vk_shader_info_t tinfo{};
                        char terr[256]{};
                        if (dw8_vk_translate_sm3_to_spv(ps->bytecode.data(),
                                                        static_cast<uint32_t>(ps->bytecode.size()),
                                                        1, &topts, &tinfo, terr, sizeof(terr)) == 0 &&
                            tinfo.spv_words && tinfo.spv_word_count > 0u) {
                            auto pr = std::make_shared<respv::Shader>();
                            if (pr->parse(tinfo.spv_words,
                                          static_cast<size_t>(tinfo.spv_word_count) * sizeof(uint32_t), false)) {
                                ps->trimmed_base_respv[eff_loc_mask] = pr;
                                base_respv = pr;
                            }
                            dw8_vk_free_shader_info(&tinfo);
                        }
                    }
                }
                if (base_respv) {
                    std::vector<uint32_t> opt_spv;
                    if (specialize_respv_ps_words(*base_respv, eff_af, ps_srgb_write, opt_spv) && !opt_spv.empty()) {
                        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                        smci.codeSize = opt_spv.size() * sizeof(uint32_t);
                        smci.pCode = opt_spv.data();
                        if (b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &spec_mod) != VK_SUCCESS) {
                            spec_mod = VK_NULL_HANDLE;
                        }
                    }
                }
                const uint64_t dt_us = (monotonic_now_ns() - t0) / 1000ULL;
                if (b.in_pso_prewarm == 0) {
                    sync_spec_us_this_call += dt_us;
                    b.sync_spec_variants_compiled++;
                    b.sync_spec_total_us += dt_us;
                    if (dt_us > b.sync_spec_max_us) b.sync_spec_max_us = dt_us;
                }
                if (spec_mod != VK_NULL_HANDLE) {
                    ps->spec_ps_modules[mod_key] = spec_mod;
                }
            }
            if (spec_mod != VK_NULL_HANDLE) {
                ps_mod = spec_mod;
                uint64_t h = ps->hash64;
                if (need_loc_trim) {
                    h ^= (static_cast<uint64_t>(eff_loc_mask + 1u) * 0x9E3779B97F4A7C15ULL) ^ 0x5031345452494DULL;
                }
                if (spec_bits != 0u) {
                    h ^= (static_cast<uint64_t>(spec_bits) * 0xBF58476D1CE4E5B9ULL) ^ 0x5350454341465352ULL;
                }
                ps_key_hash = h;
            } else if (need_loc_trim && b.builtin_ps_white != VK_NULL_HANDLE) {
#ifdef __ANDROID__
                static uint32_t s_p14_log_cnt = 0u;
                if (s_p14_log_cnt < 32u) {
                    ++s_p14_log_cnt;
                    __android_log_print(ANDROID_LOG_WARN, "DW8VK",
                                        "P1-4 white fallback #%u: vs=0x%016llx(out=0x%x) ps=0x%016llx(in=0x%x)",
                                        s_p14_log_cnt,
                                        static_cast<unsigned long long>(vs ? vs->hash64 : 0ULL),
                                        vs_avail_mask,
                                        static_cast<unsigned long long>(ps->hash64),
                                        ps->ps_in_loc_mask);
                }
#endif
                ps_mod = b.builtin_ps_white;
                ps_key_hash = 6ULL;
            } else {
                ps_mod = ps->module;
                ps_key_hash = ps->hash64;
            }
        }
    } else if (use_rhw_vs) {
        specialize_ffp_ps_mod(ps_mod, ps_key_hash);
    } else if (vs != nullptr && vs->module != VK_NULL_HANDLE) {
        const uint32_t vmask = vs->vs_out_loc_mask & 0x5u;
        if (vmask == 0x5u && b.builtin_ps_ffp != VK_NULL_HANDLE) {
            specialize_ffp_ps_mod(ps_mod, ps_key_hash);
        } else if (vmask == 0x1u && b.builtin_ps_vcol != VK_NULL_HANDLE) {
            ps_mod = b.builtin_ps_vcol;
            ps_key_hash = 5ULL;
        } else if (vmask == 0x4u) {
            ps_mod = b.builtin_ps_copy;
            ps_key_hash = 2ULL;
        } else if (b.builtin_ps_white != VK_NULL_HANDLE) {
            ps_mod = b.builtin_ps_white;
            ps_key_hash = 6ULL;
        } else {
            ps_mod = b.builtin_ps_copy;
            ps_key_hash = 2ULL;
        }
    } else {
        ps_mod = b.builtin_ps_copy;
        ps_key_hash = 2ULL;
    }

    const uint32_t stride0 = up_stride ? up_stride
                                       : (b.bound_vb_stride[0] ? b.bound_vb_stride[0]
                                                               : (fvf_stride ? fvf_stride : 32u));

    /* D3DRS_CULLMODE: 1=NONE, 2=CW->FRONT, 3=CCW->BACK (matches negative VP + CW frontFace) */
    uint32_t cull_vk = VK_CULL_MODE_NONE;
    if (b.render_states[22] == 2u) cull_vk = VK_CULL_MODE_FRONT_BIT;
    else if (b.render_states[22] == 3u) cull_vk = VK_CULL_MODE_BACK_BIT;

    const bool is_rhw_draw = use_rhw_vs || (b.bound_fvf & 0x04u) != 0u;
    const uint32_t zen = b.render_states[7] ? 1u : 0u;
    const uint32_t zwe = b.render_states[14] ? 1u : 0u;
    const uint32_t zfn = b.render_states[23] ? b.render_states[23] : 4u;
    const uint32_t raw_blend_en = b.render_states[27] ? 1u : 0u;
    uint32_t src_b = b.render_states[19] ? b.render_states[19] : 2u;
    uint32_t dst_b = b.render_states[20] ? b.render_states[20] : 1u;
    resolve_d3d_both_blend_pair(src_b, dst_b);
    const uint32_t bop   = b.render_states[171] ? b.render_states[171] : 1u;
    const uint32_t sep_a = b.render_states[206] ? 1u : 0u;
    uint32_t src_a = b.render_states[207] ? b.render_states[207] : 2u;
    uint32_t dst_a = b.render_states[208] ? b.render_states[208] : 1u;
    if (sep_a) resolve_d3d_both_blend_pair(src_a, dst_a);
    const uint32_t bop_a = b.render_states[209] ? b.render_states[209] : 1u;
    const uint32_t cwm   = b.render_states[168] & 0xFu;
    /* Mesa Turnip tu_lrz.cc:49,1525 guard: elide identity ALPHABLENDENABLE=1 (ONE, ZERO, ADD/SUB)
     * so opaque draws with ZWRITEENABLE=1 never trip "Depth write + blending" LRZ disablement. */
    const bool identity_blend = raw_blend_en != 0u &&
                                is_d3d_identity_opaque_blend(src_b, dst_b, bop, sep_a != 0u, src_a, dst_a, bop_a);
    if (identity_blend) {
        b.lrz_identity_blend_elisions++;
    }
    const uint32_t blend_en = (raw_blend_en != 0u && !identity_blend) ? 1u : 0u;

    uint32_t inst_stream_mask = 0u;
    if (!from_up && (g_vk_stream_freq[0] & 0x40000000u) != 0u) {
        for (uint32_t st = 1u; st < 4u; ++st) {
            if (((used_streams_mask >> st) & 1u) && ((g_vk_stream_freq[st] & 0x80000000u) != 0u)) {
                inst_stream_mask |= (1u << st);
            }
        }
    }

    uint32_t vhash = has_vdecl ? vdecl_content_hash : (b.bound_fvf ^ 0xA5A50000u);
    vhash ^= stride0 * 2654435761u;
    for (uint32_t st = 1u; st < 4u; ++st) {
        if ((used_streams_mask >> st) & 1u) {
            uint32_t st_stride = b.bound_vb_stride[st] ? b.bound_vb_stride[st] : stride0;
            vhash ^= (st_stride * 2246822519u) ^ (st * 3266489917u);
        }
    }
    if (inst_stream_mask != 0u) vhash ^= (inst_stream_mask * 0x9E3779B9u) ^ 0x494E5354u;
    if (is_rhw_draw && vs == nullptr) vhash ^= 0x10101010u;

    const uint32_t eff_zen = ds0 ? zen : 0u;
    const uint32_t eff_zwe = ds0 ? zwe : 0u;
    const uint32_t sten_en = (ds0 && vk_format_has_stencil(ds0->vk_fmt) && b.render_states[52]) ? 1u : 0u;
    const uint32_t two_sided = (sten_en && b.render_states[185] != 0u &&
                                ops_env_default_on("DW8_VK_TWOSIDED_STENCIL")) ? 1u : 0u;
    const uint32_t two_sided_bits = two_sided
                                        ? ((1u << 6) |
                                           ((b.render_states[189] & 0xFu) << 7) |
                                           ((b.render_states[186] & 0xFu) << 11) |
                                           ((b.render_states[187] & 0xFu) << 15) |
                                           ((b.render_states[188] & 0xFu) << 19))
                                        : 0u;
    const float user_db_scale = ops_env_float("DW8_VK_DEPTH_BIAS_SCALE", 1.0f);
    const uint32_t has_bias = (user_db_scale != 0.0f &&
                               (b.render_states[195] != 0u || b.render_states[175] != 0u)) ? 1u : 0u;
    const uint32_t cwm1 = b.render_states[190] & 0xFu;
    const uint32_t cwm2 = b.render_states[191] & 0xFu;
    const uint32_t cwm3 = b.render_states[192] & 0xFu;

    PsoKey key{};
    key.vs_hash = vs ? vs->hash64 : (use_rhw_vs ? 3ULL : 1ULL);
    key.ps_hash = ps_key_hash;
    key.vdecl_hash = vhash;
    key.prim_topology = static_cast<uint32_t>(d3d_to_vk_topology(prim_type));
    if (rt0) {
        const VkFormat srgb_rt_fmt = use_srgb_rt ? srgb_counterpart_format(rt0->vk_fmt) : VK_FORMAT_UNDEFINED;
        key.color_format = (use_srgb_rt && srgb_rt_fmt != VK_FORMAT_UNDEFINED)
                               ? static_cast<uint32_t>(srgb_rt_fmt)
                               : static_cast<uint32_t>(rt0->vk_fmt);
        key.rt_count = 1u;
        if (b.bound_rt[0] != 0) {
            for (uint32_t i = 1; i < kMaxRenderTargets; ++i) {
                if (b.bound_rt[i] != 0 && b.bound_rt[i] != kNullSurfaceId) {
                    auto rit = b.textures.find(b.bound_rt[i]);
                    if (rit != b.textures.end() && rit->second.image != VK_NULL_HANDLE &&
                        rit->second.width == rt0->width && rit->second.height == rt0->height) {
                        key.color_formats_mrt[key.rt_count - 1u] = static_cast<uint32_t>(rit->second.vk_fmt);
                        key.rt_count++;
                    }
                }
            }
        }
    } else {
        key.color_format = static_cast<uint32_t>(VK_FORMAT_UNDEFINED);
        key.rt_count = 0u;
    }
    key.depth_format = ds0 ? static_cast<uint32_t>(ds0->vk_fmt) : static_cast<uint32_t>(VK_FORMAT_UNDEFINED);
    key.cull_mode = cull_vk;
    key.depth_stencil_key = eff_zen | (eff_zwe << 1) | ((zfn & 0xFu) << 2) | two_sided_bits |
                            ((inst_stream_mask & 0xFu) << 24);
    key.blend_key = blend_en | ((src_b & 0xFu) << 1) | ((dst_b & 0xFu) << 5) | ((bop & 0x7u) << 9) |
                    (sep_a << 12) | ((src_a & 0xFu) << 13) | ((dst_a & 0xFu) << 17) |
                    ((bop_a & 0x7u) << 21) | ((cwm & 0xFu) << 24);
    key._pad = cwm1 | (cwm2 << 4) | (cwm3 << 8) | (sten_en << 12) |
               ((b.render_states[56] & 0xFu) << 13) |
               ((b.render_states[53] & 0xFu) << 17) |
               ((b.render_states[54] & 0xFu) << 21) |
               ((b.render_states[55] & 0xFu) << 25) |
               (has_bias << 29);

    if (out_ffp_vs_flags && use_rhw_vs) {
        bool has_diff = false;
        for (const auto &e : raw_elems) {
            if (e.usage == 10u && e.usage_idx == 0u) { has_diff = true; break; }
        }
        if (!has_diff) *out_ffp_vs_flags |= 1u;
    }

    auto it = b.pso_cache.find(key);
    if (it != b.pso_cache.end()) {
        b.telemetry.pso_hits++;
        return it->second;
    }

    /* Count genuine runtime miss (never count startup builtin prewarm) */
    if (b.in_pso_prewarm == 0) {
        b.telemetry.pso_misses++;
        if (ops_env_truthy("DW8_VK_STRICT_ZERO_PSO_MISS")) {
            std::fprintf(stderr,
                         "[vk_adreno][STRICT_ZERO_PSO_MISS] miss #%llu vs=0x%016llx ps=0x%016llx "
                         "vdecl=0x%08x topo=%u cf=%u df=%u rt=%u cull=%u ds=0x%08x blend=0x%08x pad=0x%08x\n",
                         static_cast<unsigned long long>(b.telemetry.pso_misses),
                         static_cast<unsigned long long>(key.vs_hash),
                         static_cast<unsigned long long>(key.ps_hash),
                         key.vdecl_hash, key.prim_topology, key.color_format, key.depth_format,
                         key.rt_count, key.cull_mode, key.depth_stencil_key, key.blend_key, key._pad);
            b.telemetry.sim_violations++;
        }
    }

    std::vector<VertexAttrDesc> attrs;
    auto find_elem = [&](uint8_t usage, uint8_t uindex) -> const RawVertexElem * {
        for (const auto &e : raw_elems) {
            if (e.usage == usage && e.usage_idx == uindex) return &e;
        }
        return nullptr;
    };
    auto stride_for_stream = [&](uint16_t st) -> uint32_t {
        if (st == 0u) return stride0;
        if (st < 4u && b.bound_vb_stride[st]) return b.bound_vb_stride[st];
        return stride0;
    };

    if (vs == nullptr) {
        if (use_rhw_vs) {
            /* builtin_vs_rhw declares Locations 0..6 */
            const RawVertexElem *e_pos = find_elem(9u /* POSITIONT */, 0u);
            if (!e_pos) e_pos = find_elem(0u /* POSITION */, 0u);
            if (!e_pos && !raw_elems.empty()) e_pos = &raw_elems[0];
            if (e_pos) attrs.push_back({0u, e_pos->stream, e_pos->offset, decl_type_to_vk_format(e_pos->type), stride_for_stream(e_pos->stream)});
            else       attrs.push_back({0u, 4u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u});

            if (const RawVertexElem *e_c0 = find_elem(10u, 0u)) {
                attrs.push_back({1u, e_c0->stream, e_c0->offset, decl_type_to_vk_format(e_c0->type), stride_for_stream(e_c0->stream)});
            } else {
                attrs.push_back({1u, 4u, 16u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u}); /* (1,1,1,1) */
            }
            if (const RawVertexElem *e_c1 = find_elem(10u, 1u)) {
                attrs.push_back({2u, e_c1->stream, e_c1->offset, decl_type_to_vk_format(e_c1->type), stride_for_stream(e_c1->stream)});
            } else {
                attrs.push_back({2u, 4u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u});
            }
            for (uint32_t k = 0; k < 4u; ++k) {
                if (const RawVertexElem *e_t = find_elem(5u, static_cast<uint8_t>(k))) {
                    attrs.push_back({3u + k, e_t->stream, e_t->offset, decl_type_to_vk_format(e_t->type), stride_for_stream(e_t->stream)});
                } else {
                    attrs.push_back({3u + k, 4u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u});
                }
            }
        }
    } else {
        for (uint32_t reg = 0; reg < 16u; ++reg) {
            if (!((vs->input_mask >> reg) & 1u)) continue;
            const RawVertexElem *match = nullptr;
            if (vs->vs_in_decls[reg].declared) {
                match = find_elem(vs->vs_in_decls[reg].usage, vs->vs_in_decls[reg].uindex);
                if (!match && vs->vs_in_decls[reg].usage == 9u /* POSITIONT */) {
                    match = find_elem(0u /* POSITION */, vs->vs_in_decls[reg].uindex);
                } else if (!match && vs->vs_in_decls[reg].usage == 0u) {
                    match = find_elem(9u, vs->vs_in_decls[reg].uindex);
                }
            }
            if (!match && !vs->vs_in_decls[reg].declared && reg < raw_elems.size()) match = &raw_elems[reg];
            if (match) {
                attrs.push_back({reg, match->stream, match->offset, decl_type_to_vk_format(match->type), stride_for_stream(match->stream)});
            } else {
                attrs.push_back({reg, 4u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u});
            }
        }
        if (attrs.empty() && !raw_elems.empty()) {
            for (size_t i = 0; i < raw_elems.size() && i < 16u; ++i) {
                const auto &e = raw_elems[i];
                attrs.push_back({static_cast<uint32_t>(i), e.stream, e.offset, decl_type_to_vk_format(e.type), stride_for_stream(e.stream)});
            }
        }
    }

    const uint64_t pso_t0 = monotonic_now_ns();
    VkPipeline pipe = build_pipeline_from_attrs(b, key, vs_mod, ps_mod, attrs);
    const uint64_t pso_dt_us = (monotonic_now_ns() - pso_t0) / 1000ULL;
    if (b.in_pso_prewarm == 0) {
        b.sync_pso_total_us += pso_dt_us;
        if (pso_dt_us > b.sync_pso_max_us) b.sync_pso_max_us = pso_dt_us;
        if (eff_zen && eff_zwe && blend_en && cwm != 0u) {
            b.lrz_depthwrite_blend_hazards++;
        }
        static uint32_t s_sync_pso_log_cnt = 0u;
        if (s_sync_pso_log_cnt < 64u || pso_dt_us >= 2000ULL) {
            ++s_sync_pso_log_cnt;
            std::fprintf(stderr,
                         "[vk_adreno][PSO_SYNC_TIMING] miss=#%llu pso_us=%llu spec_us=%llu spec_bits=0x%02x "
                         "vs=0x%016llx ps=0x%016llx max_pso_us=%llu\n",
                         static_cast<unsigned long long>(b.telemetry.pso_misses),
                         static_cast<unsigned long long>(pso_dt_us),
                         static_cast<unsigned long long>(sync_spec_us_this_call),
                         spec_bits,
                         static_cast<unsigned long long>(key.vs_hash),
                         static_cast<unsigned long long>(key.ps_hash),
                         static_cast<unsigned long long>(b.sync_pso_max_us));
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_INFO, "DW8VK",
                                "[PSO_SYNC_TIMING] miss=#%llu pso_us=%llu spec_us=%llu spec_bits=0x%02x max_pso_us=%llu",
                                static_cast<unsigned long long>(b.telemetry.pso_misses),
                                static_cast<unsigned long long>(pso_dt_us),
                                static_cast<unsigned long long>(sync_spec_us_this_call),
                                spec_bits,
                                static_cast<unsigned long long>(b.sync_pso_max_us));
#endif
        }
        if (pipe != VK_NULL_HANDLE) {
            (void)append_user_learned_pso_miss(b, key, attrs);
        }
    }
    return pipe;
}

VkPipeline get_or_build_pso(AdrenoBackend &b, uint32_t prim_type, int use_builtin_hexdof) {
    return get_or_build_pso_ex(b, prim_type, use_builtin_hexdof, 0, 0, nullptr);
}

void prewarm_builtin_only_locked(AdrenoBackend &b) {
    /* Pre-compile default fullscreen, HexDOF, CAS, SPATIAL_CR_CAS, and Gamma LUT PSOs before frame 0.
     * Legacy SGSR2 (0xBEEF0002ULL, rt_count=0) is SEALED in Phase A and removed from prewarm. */
    uint64_t saved_misses = b.telemetry.pso_misses;
    b.in_pso_prewarm++;
    const uint32_t saved_vs = b.bound_vs;
    const uint32_t saved_ps = b.bound_ps;
    const uint32_t saved_vd = b.bound_vdecl;
    const uint32_t saved_fvf = b.bound_fvf;
    uint32_t saved_rt[kMaxRenderTargets]{};
    std::memcpy(saved_rt, b.bound_rt, sizeof(saved_rt));
    const uint32_t saved_ds = b.bound_ds;
    b.bound_vs = 0u;
    b.bound_ps = 0u;
    b.bound_vdecl = 0u;
    b.bound_fvf = 0u;
    std::memset(b.bound_rt, 0, sizeof(b.bound_rt));
    b.bound_ds = 0u;

    init_default_d3d9_states(b);
    get_or_build_pso_ex(b, 4u, 0, 0, 0, nullptr);
    get_or_build_pso_ex(b, 5u, 0, 0, 0, nullptr);
    get_or_build_pso_ex(b, 4u, 1, 0, 0, nullptr);
    get_or_build_cas_pso(b);
    get_or_build_spatial_cr_cas_pso(b);
    get_or_build_gamma_lut_pso(b);

    b.bound_vs = saved_vs;
    b.bound_ps = saved_ps;
    b.bound_vdecl = saved_vd;
    b.bound_fvf = saved_fvf;
    std::memcpy(b.bound_rt, saved_rt, sizeof(saved_rt));
    b.bound_ds = saved_ds;
    b.in_pso_prewarm--;
    b.telemetry.pso_misses = saved_misses;
    b.telemetry.prewarm_pso_loaded = b.pso_cache.size();
}

void prewarm_builtin_psos(AdrenoBackend &b) {
    parallel_prewarm_psos(b);
}

} /* namespace dw8::vk */

extern "C" {

int dw8_vk_begin_scene(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;
    rhi_cbs().on_begin_frame(b.out_width, b.out_height);
    ensure_frame_cmd_begun(b);
    return 1;
}

int dw8_vk_end_scene(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;
    end_rendering_if_active(b);
    rhi_cbs().on_end_frame();
    return 1;
}

int dw8_vk_clear(uint32_t count, const void *rects, uint32_t flags,
                 uint32_t color_argb, float z, uint32_t stencil) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    TextureObj *rt = active_color_target(b);
    TextureObj *ds = active_depth_target(b);
    if (!rt && !ds) return 1;

    uint32_t pending_rt_count = rt ? 1u : 0u;
    if (rt && b.bound_rt[0] != 0u) {
        for (uint32_t i = 1u; i < kMaxRenderTargets; ++i) {
            if (b.bound_rt[i] != 0u && b.bound_rt[i] != kNullSurfaceId) {
                auto it = b.textures.find(b.bound_rt[i]);
                if (it != b.textures.end() && it->second.image != VK_NULL_HANDLE &&
                    it->second.width == rt->width && it->second.height == rt->height) {
                    pending_rt_count++;
                }
            }
        }
    }
    const bool use_srgb_rt = (rt != nullptr) && (b.render_states[194] != 0u) && (rt->view_srgb != VK_NULL_HANDLE);
    const VkImageView cv0_view = (rt != nullptr) ? (use_srgb_rt ? rt->view_srgb : rt->view) : VK_NULL_HANDLE;
    const uint64_t cv0_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cv0_view));
    const uint64_t dv_u64  = ds ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ds->view)) : 0ULL;
    const uint32_t cw = (rt && ds) ? std::min(rt->width, ds->width) : (rt ? rt->width : ds->width);
    const uint32_t ch = (rt && ds) ? std::min(rt->height, ds->height) : (rt ? rt->height : ds->height);
    if (cw == 0u || ch == 0u) return 1;

    /* If an earlier pass is still open for a DIFFERENT RT/DS configuration, close it BEFORE checking
     * whether this Clear can be promoted to pass-entry VK_ATTACHMENT_LOAD_OP_CLEAR (tu_lrz.cc M-08). */
    if (b.rendering_active) {
        bool same_pass = (b.active_pass_rt_count == pending_rt_count) &&
                         (b.active_pass_rw == cw) &&
                         (b.active_pass_rh == ch) &&
                         (b.active_pass_ds == b.bound_ds) &&
                         (b.active_pass_color_view0 == cv0_u64) &&
                         (b.active_pass_depth_view == dv_u64) &&
                         (b.cur_render_srgb == (use_srgb_rt ? 1 : 0));
        for (uint32_t i = 0; i < kMaxRenderTargets && same_pass; ++i) {
            if (b.active_pass_rt[i] != b.bound_rt[i]) same_pass = false;
        }
        if (!same_pass) {
            end_rendering_if_active(b);
        }
    }

    const float clr_rgba[4] = {
        ((color_argb >> 16) & 0xFFu) / 255.0f,
        ((color_argb >> 8) & 0xFFu) / 255.0f,
        (color_argb & 0xFFu) / 255.0f,
        ((color_argb >> 24) & 0xFFu) / 255.0f
    };

    VkClearAttachment atts[5]{};
    uint32_t att_cnt = 0;
    if ((flags & 1u) && rt != nullptr) { /* D3DCLEAR_TARGET */
        const uint32_t rt_cnt = std::max<uint32_t>(1u, std::min<uint32_t>(pending_rt_count, 4u));
        for (uint32_t ci = 0; ci < rt_cnt && att_cnt < 4u; ++ci) {
            atts[att_cnt].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            atts[att_cnt].colorAttachment = ci;
            for (uint32_t c = 0; c < 4u; ++c) atts[att_cnt].clearValue.color.float32[c] = clr_rgba[c];
            att_cnt++;
        }
    }
    if ((flags & 6u) && ds != nullptr) { /* D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL */
        VkImageAspectFlags d_asp = 0u;
        if (flags & 2u) d_asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & 4u) && vk_format_has_stencil(ds->vk_fmt)) d_asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (d_asp != 0u) {
            atts[att_cnt].aspectMask = d_asp;
            atts[att_cnt].clearValue.depthStencil = {z, stencil};
            att_cnt++;
            if (flags & 2u) ds->depth_copy_dirty = 1;
        }
    }
    if (att_cnt == 0u) return 1;

    TextureObj *vp_tgt = rt ? rt : ds;
    const bool is_main_rt = (rt != nullptr && b.bound_rt[0] == 0u) ||
                            (rt == nullptr && ds == &b.scene_depth);
    const int32_t log_w = is_main_rt
                              ? static_cast<int32_t>(std::max(b.guest_bb_w, 1u))
                              : static_cast<int32_t>(vp_tgt->guest_w ? vp_tgt->guest_w : cw);
    const int32_t log_h = is_main_rt
                              ? static_cast<int32_t>(std::max(b.guest_bb_h, 1u))
                              : static_cast<int32_t>(vp_tgt->guest_h ? vp_tgt->guest_h : ch);
    const float sx = static_cast<float>(cw) / std::max(static_cast<float>(log_w), 1.0f);
    const float sy = static_cast<float>(ch) / std::max(static_cast<float>(log_h), 1.0f);

    /* Base D3D9 clear clip box in guest logical coordinates: (target_bounds ∩ viewport ∩ scissor_if_enabled) */
    int32_t clip_x0 = std::max<int32_t>(0, static_cast<int32_t>(b.cur_vp_x));
    int32_t clip_y0 = std::max<int32_t>(0, static_cast<int32_t>(b.cur_vp_y));
    const int32_t vp_w = static_cast<int32_t>(b.cur_vp_w ? b.cur_vp_w : static_cast<uint32_t>(log_w));
    const int32_t vp_h = static_cast<int32_t>(b.cur_vp_h ? b.cur_vp_h : static_cast<uint32_t>(log_h));
    int32_t clip_x1 = std::min<int32_t>(log_w, static_cast<int32_t>(b.cur_vp_x) + vp_w);
    int32_t clip_y1 = std::min<int32_t>(log_h, static_cast<int32_t>(b.cur_vp_y) + vp_h);
    if (b.scissor_enable) {
        const int32_t sc_x0 = b.cur_scissor.offset.x;
        const int32_t sc_y0 = b.cur_scissor.offset.y;
        const int32_t sc_x1 = sc_x0 + static_cast<int32_t>(b.cur_scissor.extent.width);
        const int32_t sc_y1 = sc_y0 + static_cast<int32_t>(b.cur_scissor.extent.height);
        clip_x0 = std::max(clip_x0, sc_x0);
        clip_y0 = std::max(clip_y0, sc_y0);
        clip_x1 = std::min(clip_x1, sc_x1);
        clip_y1 = std::min(clip_y1, sc_y1);
    }
    if (clip_x1 <= clip_x0 || clip_y1 <= clip_y0) return 1;

    struct D3DRectI32 { int32_t x1, y1, x2, y2; };
    const auto *in_rects = (count > 0u && rects != nullptr) ? static_cast<const D3DRectI32 *>(rects) : nullptr;
    const uint32_t req_cnt = in_rects ? count : 1u;

    std::vector<VkClearRect> clear_rects;
    clear_rects.reserve(req_cnt);
    for (uint32_t ri = 0; ri < req_cnt; ++ri) {
        int32_t gx0 = in_rects ? std::max(clip_x0, in_rects[ri].x1) : clip_x0;
        int32_t gy0 = in_rects ? std::max(clip_y0, in_rects[ri].y1) : clip_y0;
        int32_t gx1 = in_rects ? std::min(clip_x1, in_rects[ri].x2) : clip_x1;
        int32_t gy1 = in_rects ? std::min(clip_y1, in_rects[ri].y2) : clip_y1;
        if (gx1 <= gx0 || gy1 <= gy0) continue;

        int32_t px0 = static_cast<int32_t>(std::lround(static_cast<float>(gx0) * sx));
        int32_t py0 = static_cast<int32_t>(std::lround(static_cast<float>(gy0) * sy));
        int32_t px1 = static_cast<int32_t>(std::lround(static_cast<float>(gx1) * sx));
        int32_t py1 = static_cast<int32_t>(std::lround(static_cast<float>(gy1) * sy));
        px0 = std::max<int32_t>(0, std::min<int32_t>(px0, static_cast<int32_t>(cw)));
        py0 = std::max<int32_t>(0, std::min<int32_t>(py0, static_cast<int32_t>(ch)));
        px1 = std::max<int32_t>(px0, std::min<int32_t>(px1, static_cast<int32_t>(cw)));
        py1 = std::max<int32_t>(py0, std::min<int32_t>(py1, static_cast<int32_t>(ch)));
        if (px1 <= px0 || py1 <= py0) continue;

        VkClearRect cr{};
        cr.rect.offset = {px0, py0};
        cr.rect.extent = {static_cast<uint32_t>(px1 - px0), static_cast<uint32_t>(py1 - py0)};
        cr.baseArrayLayer = 0u;
        cr.layerCount = 1u;
        clear_rects.push_back(cr);

        if ((flags & 1u) && rt != nullptr) {
            mark_color_rt_dirty_rect(*rt, px0, py0, px1, py1);
            if (b.bound_rt[0] != 0u) {
                for (uint32_t ci = 1u; ci < kMaxRenderTargets; ++ci) {
                    if (b.bound_rt[ci] != 0u && b.bound_rt[ci] != kNullSurfaceId) {
                        auto rit = b.textures.find(b.bound_rt[ci]);
                        if (rit != b.textures.end()) mark_color_rt_dirty_rect(rit->second, px0, py0, px1, py1);
                    }
                }
            }
        }
    }

    if (clear_rects.empty()) return 1;

    /* Mesa Turnip tu_lrz.cc M-08 fast-clear promotion:
     * When starting a fresh render pass (!b.rendering_active) with a full-surface clear rectangle,
     * promote directly into VkRenderingInfo VK_ATTACHMENT_LOAD_OP_CLEAR instead of opening with
     * LOAD_OP_LOAD + mid-pass vkCmdClearAttachments (preserving Adreno 840 GMEM + LRZ fast-clear). */
    const bool full_rect = (clear_rects.size() == 1u) &&
                           (clear_rects[0].rect.offset.x == 0) &&
                           (clear_rects[0].rect.offset.y == 0) &&
                           (clear_rects[0].rect.extent.width == cw) &&
                           (clear_rects[0].rect.extent.height == ch);
    const bool lrz_fast_depth_ok = ((flags & 2u) == 0u) || (z == 0.0f || z == 1.0f);
    if (!b.rendering_active && full_rect && lrz_fast_depth_ok &&
        ops_env_truthy("DW8_VK_VVL_SPLIT_CLEAR_RECTS") == 0) {
        PassEntryClearInfo ec{};
        ec.clear_color = ((flags & 1u) != 0u) && (rt != nullptr);
        ec.clear_depth = ((flags & 2u) != 0u) && (ds != nullptr);
        ec.clear_stencil = ((flags & 4u) != 0u) && (ds != nullptr) && vk_format_has_stencil(ds->vk_fmt);
        for (uint32_t c = 0; c < 4u; ++c) ec.color_rgba[c] = clr_rgba[c];
        ec.depth_val = z;
        ec.stencil_val = stencil;
        ensure_rendering_started(b, &ec);
        b.lrz_load_op_clear_promotions++;
        if (bisect_is_target_frame(b)) {
            bisect_on_clear(b, flags, color_argb, z);
        }
        return 1;
    }

    ensure_rendering_started(b, nullptr);
    if (bisect_is_target_frame(b)) {
        bisect_on_clear(b, flags, color_argb, z);
    }

    for (size_t base = 0; base < clear_rects.size(); base += kEncMaxClearRects) {
        const uint32_t batch = static_cast<uint32_t>(
            std::min<size_t>(kEncMaxClearRects, clear_rects.size() - base));
        EncClearPayload cp{};
        cp.frame_idx = b.cur_frame;
        cp.att_cnt = att_cnt;
        cp.rect_cnt = batch;
        for (uint32_t ai = 0; ai < att_cnt; ++ai) cp.atts[ai] = atts[ai];
        for (uint32_t ri = 0; ri < batch; ++ri) cp.rects[ri] = clear_rects[base + ri];
        enc_push_and_wake(b, ENC_OP_CLEAR, &cp, sizeof(cp));
    }
    return 1;
}

void dw8_vk_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    b.dump_frames.clear();
    if (ppm_path && ppm_path[0]) {
        b.dump_frames.push_back({frame_num, std::string(ppm_path)});
    }
}

void dw8_vk_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (ppm_path && ppm_path[0]) {
        b.dump_frames.push_back({frame_num, std::string(ppm_path)});
    }
}

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
extern "C" void dw8_combat_vk_drain_deferred_for_soak(void);
static std::atomic<uint32_t> g_combat_soak_post_present_drain_frames{0u};
#endif

static bool ensure_rt_readback_buffers(dw8::vk::AdrenoBackend &b, dw8::vk::TextureObj &rt, uint32_t need_bytes);

int dw8_vk_present_frame(uint32_t /*dirty_src_rect*/, uint32_t /*dirty_dst_rect*/, uint32_t frame_num) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    /* WindowLeaseGuard MUST live OUTSIDE std::lock_guard<std::recursive_mutex> lk(b.mtx) (Chapter 6 §6.1) */
    WindowLeaseGuard lease_guard;
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;
    if (dw8_watchdog_heartbeat) dw8_watchdog_heartbeat(1); /* 1 = RENDER */

    const uint64_t pres_start_ns = monotonic_now_ns();
    end_rendering_if_active(b);
    VkCommandBuffer cmd = ensure_frame_cmd_begun(b);

    /* Zero-mid-frame-submit pipelined staging for active GetRenderTargetData RTs and all <=16x16 color RTs
     * (e.g. 1x1 R32F HDR luminance auto-exposure & SH lightprobes) inside the normal Present() submit. */
    if (!b.bench_cpu_only) {
        const uint32_t slot = b.cur_frame;
        auto stage_rt_if_needed = [&](TextureObj &tx) {
            if (!tx.rb_dirty_in_open_cmd || tx.is_depth ||
                tx.image == VK_NULL_HANDLE || tx.layout == VK_IMAGE_LAYOUT_UNDEFINED ||
                tx.width == 0u || tx.height == 0u) {
                return;
            }
            const bool small_color_rt = (tx.is_rt != 0 && tx.width <= 16u && tx.height <= 16u);
            if (!tx.rb_auto_stage && !small_color_rt) {
                return;
            }
            if (tx.rb_buf[slot] == VK_NULL_HANDLE) {
                uint32_t trb = 0u, trs = 0u;
                const uint64_t tsz = vk_fmt_level_bytes(tx.vk_fmt, tx.width, tx.height, 1u, &trb, &trs);
                if (tsz == 0u || tsz > 64ULL * 1024ULL * 1024ULL ||
                    !ensure_rt_readback_buffers(b, tx, static_cast<uint32_t>(tsz))) {
                    return;
                }
            }
            transition_image_barrier(b, cmd, tx.image, VK_IMAGE_ASPECT_COLOR_BIT, tx.layout,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            tx.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            if (b.enc_running.load(std::memory_order_acquire)) {
                EncCopyImgToBufPayload cp{};
                cp.frame_idx = slot;
                cp.w = tx.width;
                cp.h = tx.height;
                cp.img_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                cp.img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tx.image));
                cp.buf_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tx.rb_buf[slot]));
                enc_push_and_wake(b, ENC_OP_COPY_IMG_TO_BUF, &cp, sizeof(cp));
            } else {
                VkBufferImageCopy bic{};
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bic.imageExtent = {tx.width, tx.height, 1};
                b.vk.pfn_vkCmdCopyImageToBuffer(cmd, tx.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                tx.rb_buf[slot], 1, &bic);
            }
            transition_image_barrier(b, cmd, tx.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT);
            tx.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (tx.rb_latest_completed_slot == static_cast<int8_t>(slot)) {
                tx.rb_latest_completed_slot = -1;
            }
            tx.rb_dirty_in_open_cmd = 0u;
            tx.rb_slot_valid[slot] = 1u;
            tx.rb_latest_submitted_slot = static_cast<int8_t>(slot);
        };
        stage_rt_if_needed(b.scene_rt);
        for (auto &kv : b.textures) {
            stage_rt_if_needed(kv.second);
        }
    }

    /* Ensure composite_rt holds final 3040x1904 image */
    if (b.scene_rt.image != VK_NULL_HANDLE && b.composite_rt.image != VK_NULL_HANDLE &&
        b.scene_touched_this_frame && !b.composite_touched_this_frame) {
        resolve_scene_to_composite(b, cmd);
    }

    std::vector<std::string> dump_paths;
    for (const auto &req : b.dump_frames) {
        if (req.frame_num == frame_num && !req.path.empty()) {
            dump_paths.push_back(req.path);
        }
    }
    if (b.dump_frames.empty()) {
        const char *env_dump = std::getenv("DW8_DUMP_FRAME");
        if (env_dump && env_dump[0]) {
            const char *env_dfn = std::getenv("DW8_DUMP_FRAME_NUM");
            const uint32_t want_fn = (env_dfn && env_dfn[0]) ? static_cast<uint32_t>(std::strtoul(env_dfn, nullptr, 10)) : 0u;
            if (want_fn == 0u || want_fn == frame_num) {
                dump_paths.emplace_back(env_dump);
            }
        }
    }

    VkBuffer dump_buf = VK_NULL_HANDLE;
    VkDeviceMemory dump_mem = VK_NULL_HANDLE;
    TextureObj *src_img = (b.composite_rt.image != VK_NULL_HANDLE &&
                           b.composite_rt.layout != VK_IMAGE_LAYOUT_UNDEFINED)
                              ? &b.composite_rt : &b.scene_rt;
    /* Post-SPATIAL_CR_CAS 256x3 Gamma LUT (DW8_VK_GAMMA_LUT=1 default; identity bypass when ramp is identity or env=0) */
    if (src_img != nullptr && src_img->image != VK_NULL_HANDLE &&
        src_img->layout != VK_IMAGE_LAYOUT_UNDEFINED &&
        ops_env_default_on("DW8_VK_GAMMA_LUT") && !b.gamma_is_identity) {
        if (!b.scene_touched_this_frame && !b.composite_touched_this_frame && !b.gamma_lut_dirty &&
            b.gamma_out_rt.image != VK_NULL_HANDLE &&
            b.gamma_out_rt.layout != VK_IMAGE_LAYOUT_UNDEFINED &&
            b.gamma_out_rt.width == src_img->width && b.gamma_out_rt.height == src_img->height) {
            src_img = &b.gamma_out_rt;
        } else if (apply_post_upscale_gamma_lut(b, cmd, *src_img)) {
            src_img = &b.gamma_out_rt;
        }
    }
    if (bisect_is_target_frame(b)) {
        bisect_on_present_finalize(b, frame_num, src_img);
        cmd = ensure_frame_cmd_begun(b);
    }
    if (!dump_paths.empty() && src_img->image != VK_NULL_HANDLE) {
        const uint32_t sz = src_img->width * src_img->height * 4u;
        /* Prefer HOST_VISIBLE | HOST_CACHED for fast bulk CPU readback on WSL2 Dozen/PCIe */
        VkBufferCreateInfo dbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        dbci.size = sz;
        dbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        dbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &dbci, nullptr, &dump_buf) == VK_SUCCESS) {
            VkMemoryRequirements dmr{};
            b.vk.pfn_vkGetBufferMemoryRequirements(b.device, dump_buf, &dmr);
            const VkMemoryPropertyFlags want_cached =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            const VkMemoryPropertyFlags want_coherent =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            uint32_t dmt = UINT32_MAX;
            for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
                if (((dmr.memoryTypeBits >> i) & 1u) &&
                    (b.mem_props.memoryTypes[i].propertyFlags & want_cached) == want_cached) {
                    dmt = i;
                    break;
                }
            }
            if (dmt == UINT32_MAX) {
                for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
                    if (((dmr.memoryTypeBits >> i) & 1u) &&
                        (b.mem_props.memoryTypes[i].propertyFlags & want_coherent) == want_coherent) {
                        dmt = i;
                        break;
                    }
                }
            }
            if (dmt != UINT32_MAX) {
                VkMemoryAllocateInfo dmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                dmai.allocationSize = dmr.size;
                dmai.memoryTypeIndex = dmt;
                if (b.vk.pfn_vkAllocateMemory(b.device, &dmai, nullptr, &dump_mem) == VK_SUCCESS) {
                    b.vk.pfn_vkBindBufferMemory(b.device, dump_buf, dump_mem, 0);
                } else {
                    b.vk.pfn_vkDestroyBuffer(b.device, dump_buf, nullptr);
                    dump_buf = VK_NULL_HANDLE;
                }
            } else {
                b.vk.pfn_vkDestroyBuffer(b.device, dump_buf, nullptr);
                dump_buf = VK_NULL_HANDLE;
            }
        }
        if (dump_buf != VK_NULL_HANDLE) {
            transition_image_barrier(b, cmd, src_img->image, VK_IMAGE_ASPECT_COLOR_BIT, src_img->layout,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            src_img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            if (b.enc_running.load(std::memory_order_acquire)) {
                EncCopyImgToBufPayload cp{};
                cp.frame_idx = b.cur_frame;
                cp.w = src_img->width;
                cp.h = src_img->height;
                cp.img_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                cp.img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src_img->image));
                cp.buf_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dump_buf));
                enc_push_and_wake(b, ENC_OP_COPY_IMG_TO_BUF, &cp, sizeof(cp));
            } else {
                VkBufferImageCopy bic{};
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bic.imageExtent = {src_img->width, src_img->height, 1};
                b.vk.pfn_vkCmdCopyImageToBuffer(cmd, src_img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                dump_buf, 1, &bic);
            }
        }
    }

#ifdef __ANDROID__
    int android_present_ok = 1;
    if (dw8_android_begin_present) {
        DW8_X28_ENTER_HOST();
        android_present_ok = dw8_android_begin_present();
        DW8_X28_EXIT_HOST();
    }
#endif

    FrameSync &fs = b.frames[b.cur_frame];
    uint32_t swap_idx = 0;
    bool has_swap = (!b.headless_offscreen && b.swapchain != VK_NULL_HANDLE);
    if (lease_guard.active && !lease_guard.acquired) {
        has_swap = false;
    } else if (has_swap && dw8_android_get_active_bound_gen) {
        const uint32_t active_gen = dw8_android_get_active_bound_gen();
        if (active_gen == 0u || static_cast<uint32_t>(b.surface_gen) != active_gen) {
            has_swap = false;
        }
    }
#ifdef __ANDROID__
    if (!android_present_ok) has_swap = false;
#endif
    if (has_swap) {
        VkResult ar = b.vk.pfn_vkAcquireNextImageKHR(b.device, b.swapchain, kFenceTimeoutNs,
                                                     fs.img_avail, VK_NULL_HANDLE, &swap_idx);
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
            has_swap = false;
        } else {
            transition_image_barrier(b, cmd, src_img->image, VK_IMAGE_ASPECT_COLOR_BIT, src_img->layout,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            src_img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

            transition_image_barrier(b, cmd, b.swap_images[swap_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            if (b.enc_running.load(std::memory_order_acquire)) {
                EncBlitImagePayload sbp{};
                sbp.frame_idx = b.cur_frame;
                sbp.sw = static_cast<int32_t>(src_img->width);
                sbp.sh = static_cast<int32_t>(src_img->height);
                sbp.dw = static_cast<int32_t>(b.out_width);
                sbp.dh = static_cast<int32_t>(b.out_height);
                sbp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                sbp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                sbp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src_img->image));
                sbp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.swap_images[swap_idx]));
                enc_push_and_wake(b, ENC_OP_BLIT_IMAGE, &sbp, sizeof(sbp));
            } else {
                VkImageBlit sb{};
                sb.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                sb.srcOffsets[1] = {static_cast<int32_t>(src_img->width), static_cast<int32_t>(src_img->height), 1};
                sb.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                sb.dstOffsets[1] = {static_cast<int32_t>(b.out_width), static_cast<int32_t>(b.out_height), 1};
                b.vk.pfn_vkCmdBlitImage(cmd, src_img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        b.swap_images[swap_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        1, &sb, VK_FILTER_LINEAR);
            }
            transition_image_barrier(b, cmd, b.swap_images[swap_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);
        }
    }

    const VkSemaphore present_sem =
        (has_swap && swap_idx < b.swap_render_done.size() &&
         b.swap_render_done[swap_idx] != VK_NULL_HANDLE)
            ? b.swap_render_done[swap_idx]
            : fs.render_done;

    VkResult sr = VK_SUCCESS;
    if (b.enc_running.load(std::memory_order_acquire)) {
        const uint64_t seq = b.enc_pushed_seq.fetch_add(1, std::memory_order_relaxed) + 1ULL;
        EncSubmitPresentPayload sp{};
        sp.frame_idx = b.cur_frame;
        sp.has_swap = has_swap ? 1u : 0u;
        sp.seq = seq;
        sp.img_avail_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fs.img_avail));
        sp.render_done_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(present_sem));
        sp.in_flight_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fs.in_flight));
        sp.dma_sem_u64 = (b.pending_dma_wait_val > 0)
                             ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.dma_timeline_sem)) : 0ULL;
        sp.dma_wait_val = b.pending_dma_wait_val;
        b.pending_dma_wait_val = 0;
        enc_push_and_wake(b, ENC_OP_SUBMIT_PRESENT, &sp, sizeof(sp));

        std::unique_lock<std::mutex> wlk(b.enc_wake_mtx);
        b.enc_done_cv.wait_for(wlk, std::chrono::seconds(2), [&]() {
            return b.enc_done_seq.load(std::memory_order_acquire) >= seq ||
                   !b.enc_running.load(std::memory_order_acquire);
        });
        b.recording_frame = 0;
        sr = static_cast<VkResult>(b.enc_last_submit_rc.load(std::memory_order_acquire));
    } else {
        b.vk.pfn_vkEndCommandBuffer(cmd);
        b.recording_frame = 0;

        VkSemaphoreSubmitInfo wait_infos[2]{};
        uint32_t wait_cnt = 0;
        if (has_swap) {
            wait_infos[wait_cnt].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait_infos[wait_cnt].semaphore = fs.img_avail;
            wait_infos[wait_cnt].stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            wait_cnt++;
        }
        if (b.pending_dma_wait_val > 0 && b.dma_timeline_sem != VK_NULL_HANDLE) {
            wait_infos[wait_cnt].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait_infos[wait_cnt].semaphore = b.dma_timeline_sem;
            wait_infos[wait_cnt].value = b.pending_dma_wait_val;
            wait_infos[wait_cnt].stageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            wait_cnt++;
            b.pending_dma_wait_val = 0;
        }
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbsi.commandBuffer = cmd;
        VkSemaphoreSubmitInfo sig_si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig_si.semaphore = present_sem;
        sig_si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si2.waitSemaphoreInfoCount = wait_cnt;
        si2.pWaitSemaphoreInfos = wait_cnt ? wait_infos : nullptr;
        si2.commandBufferInfoCount = 1;
        si2.pCommandBufferInfos = &cbsi;
        si2.signalSemaphoreInfoCount = has_swap ? 1u : 0u;
        si2.pSignalSemaphoreInfos = &sig_si;

        b.vk.pfn_vkResetFences(b.device, 1, &fs.in_flight);
        sr = b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1, &si2, fs.in_flight);
    }

    if (sr == VK_ERROR_DEVICE_LOST) {
        if (dump_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, dump_buf, nullptr);
        if (dump_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, dump_mem, nullptr);
#ifdef __ANDROID__
        if (dw8_android_end_present) {
            DW8_X28_ENTER_HOST();
            dw8_android_end_present();
            DW8_X28_EXIT_HOST();
        }
#endif
        dw8_vk_handle_device_lost();
        return 0;
    }

    if (dump_buf != VK_NULL_HANDLE) {
        const uint32_t max_dump_waits =
            (b.phys_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 15u : 2u;
        VkResult dump_wr = VK_TIMEOUT;
        for (uint32_t wi = 0; wi < max_dump_waits && dump_wr == VK_TIMEOUT; ++wi) {
            dump_wr = b.vk.pfn_vkWaitForFences(b.device, 1, &fs.in_flight, VK_TRUE, kFenceTimeoutNs);
            if (dump_wr == VK_TIMEOUT && dw8_watchdog_heartbeat) {
                dw8_watchdog_heartbeat(1);
            }
        }
        if (dump_wr == VK_SUCCESS) {
            uint8_t *ptr = nullptr;
            const size_t px_cnt = static_cast<size_t>(src_img->width) * src_img->height;
            if (b.vk.pfn_vkMapMemory(b.device, dump_mem, 0, px_cnt * 4u, 0, reinterpret_cast<void **>(&ptr)) == VK_SUCCESS && ptr) {
                /* Bulk memcpy into cached RAM before BGRA->RGBA swizzle to avoid 15-27s WC scalar stalls */
                std::vector<uint8_t> bgra(px_cnt * 4u);
                std::memcpy(bgra.data(), ptr, px_cnt * 4u);
                b.vk.pfn_vkUnmapMemory(b.device, dump_mem);
                std::vector<uint8_t> rgba(px_cnt * 4u);
                for (size_t i = 0; i < px_cnt; ++i) {
                    rgba[i * 4 + 0] = bgra[i * 4 + 2];
                    rgba[i * 4 + 1] = bgra[i * 4 + 1];
                    rgba[i * 4 + 2] = bgra[i * 4 + 0];
                    rgba[i * 4 + 3] = bgra[i * 4 + 3];
                }
                for (const auto &dp : dump_paths) {
                    if (FILE *fp = std::fopen(dp.c_str(), "wb")) {
                        std::fprintf(fp, "P6\n%u %u\n255\n", src_img->width, src_img->height);
                        std::vector<uint8_t> rgb(px_cnt * 3u);
                        for (size_t i = 0; i < px_cnt; ++i) {
                            rgb[i * 3 + 0] = rgba[i * 4 + 0];
                            rgb[i * 3 + 1] = rgba[i * 4 + 1];
                            rgb[i * 3 + 2] = rgba[i * 4 + 2];
                        }
                        std::fwrite(rgb.data(), 1, rgb.size(), fp);
                        std::fclose(fp);
                    }
                }
                std::fprintf(stderr,
                             "[vk_adreno] Frame #%u telemetry: rt=%ux%u rt3d=%ux%u drs=%d pso_hits=%llu pso_misses=%llu prewarm_pso=%llu rs194=%u depth_dc=%llu dram_saved_mb=%.2f fdm=%d cpu_only=%d vuid=%llu sim_viol=%llu\n",
                             frame_num, src_img->width, src_img->height,
                             b.scene_width, b.scene_height, b.drs_level,
                             static_cast<unsigned long long>(b.telemetry.pso_hits),
                             static_cast<unsigned long long>(b.telemetry.pso_misses),
                             static_cast<unsigned long long>(b.telemetry.prewarm_pso_loaded),
                             b.render_states[194],
                             static_cast<unsigned long long>(b.telemetry.transient_depth_dont_care_passes),
                             static_cast<double>(b.telemetry.dram_bw_saved_bytes) / (1024.0 * 1024.0),
                             b.telemetry.fdm_active,
                             b.bench_cpu_only,
                             static_cast<unsigned long long>(b.vuid_errors.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(b.telemetry.sim_violations));
            }
            b.vk.pfn_vkDestroyBuffer(b.device, dump_buf, nullptr);
            if (dump_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, dump_mem, nullptr);
        } else {
            /* Never destroy an in-flight buffer on VK_TIMEOUT / error (prevents VUID-vkDestroyBuffer-buffer-00922). */
            fs.deferred_buffers.push_back(dump_buf);
            if (dump_mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(dump_mem);
            if (dump_wr == VK_ERROR_DEVICE_LOST) {
#ifdef __ANDROID__
                if (dw8_android_end_present) {
                    DW8_X28_ENTER_HOST();
                    dw8_android_end_present();
                    DW8_X28_EXIT_HOST();
                }
#endif
                dw8_vk_handle_device_lost();
                return 0;
            }
        }
    }

    uint64_t refresh_ns = 0ULL;
    if (has_swap && b.has_display_timing && b.vk.pfn_vkGetRefreshCycleDurationGOOGLE) {
        VkRefreshCycleDurationGOOGLE rcd{};
        if (b.vk.pfn_vkGetRefreshCycleDurationGOOGLE(b.device, b.swapchain, &rcd) == VK_SUCCESS &&
            rcd.refreshDuration > 0) {
            refresh_ns = rcd.refreshDuration;
        }
    }
    if (!b.pacer_inited || b.pacer.has_display_timing != static_cast<uint8_t>(b.has_display_timing ? 1u : 0u)) {
        dw8_present_pacer_init(&b.pacer, refresh_ns, 2u, b.has_display_timing, 0);
        b.pacer_inited = true;
    } else if (refresh_ns > 0ULL) {
        b.pacer.refresh_ns = refresh_ns;
    }
    if (has_swap && b.has_display_timing && b.vk.pfn_vkGetPastPresentationTimingGOOGLE) {
        uint32_t pt_cnt = 0;
        if (b.vk.pfn_vkGetPastPresentationTimingGOOGLE(b.device, b.swapchain, &pt_cnt, nullptr) == VK_SUCCESS &&
            pt_cnt > 0u) {
            VkPastPresentationTimingGOOGLE pts[8]{};
            uint32_t cap = (pt_cnt > 8u) ? 8u : pt_cnt;
            if (b.vk.pfn_vkGetPastPresentationTimingGOOGLE(b.device, b.swapchain, &cap, pts) == VK_SUCCESS) {
                for (uint32_t i = 0; i < cap; ++i) {
                    dw8_present_pacer_on_past_timing(&b.pacer,
                                                     pts[i].actualPresentTime,
                                                     pts[i].earliestPresentTime,
                                                     pts[i].presentMargin);
                }
            }
        }
    }
    const uint64_t desired_present_ns = dw8_present_pacer_next_deadline(&b.pacer, monotonic_now_ns());

    if (has_swap) {
        VkPresentTimeGOOGLE ptime{0, 0};
        VkPresentTimesInfoGOOGLE pti{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
        if (b.has_display_timing && b.pacer.effective_mode == DW8_PACER_MODE_ANCHORED &&
            desired_present_ns > 0ULL) {
            /* Anchored 120 Hz display 2:1 pacing -> 60 Hz cadence (real GOOGLE timing or pure-C virtual clock in sim) */
            ptime.desiredPresentTime = desired_present_ns;
            pti.swapchainCount = 1;
            pti.pTimes = &ptime;
        }
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        if (pti.swapchainCount == 1) pi.pNext = &pti;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &present_sem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &b.swapchain;
        pi.pImageIndices = &swap_idx;
        VkResult pr = b.vk.pfn_vkQueuePresentKHR(b.gfx_queue, &pi);
        if (pr == VK_ERROR_DEVICE_LOST) dw8_vk_handle_device_lost();
    }

#ifdef __ANDROID__
    if (dw8_android_end_present) {
        DW8_X28_ENTER_HOST();
        dw8_android_end_present();
        DW8_X28_EXIT_HOST();
    }
#endif

    const uint64_t pres_end_ns = monotonic_now_ns();
    const uint64_t frame_dur_ns = (b.last_present_ns > 0 && pres_end_ns > b.last_present_ns)
                                      ? (pres_end_ns - b.last_present_ns)
                                      : (pres_end_ns - pres_start_ns);
    b.last_present_ns = pres_end_ns;
    b.telemetry.last_frame_ms = static_cast<double>(frame_dur_ns) / 1e6;
    const float last_frame_ms = static_cast<float>(b.telemetry.last_frame_ms);

    /* D-17: Integer 1|2 frame-step governor (strictly default OFF; cutscene guard AB9A90==2 && ABBAB8!=2) */
    if (!b.frame_step_gov_inited) {
        dw8_frame_step_gov_init(&b.frame_step_gov);
        b.frame_step_gov_inited = true;
    }
    if (b.frame_step_gov.enabled && g_dw8_mem_base && dw8_mem_is_committed &&
        dw8_mem_is_committed(DW8_FRAME_STEP_GUEST_ADDR, 4u) &&
        dw8_mem_is_committed(DW8_FRAME_STEP_CUTSCENE_ADDR, 4u)) {
        uint32_t cur_ab9a90 = 0u;
        uint32_t cur_abbab8 = 0u;
        std::memcpy(&cur_ab9a90, g_dw8_mem_base + DW8_FRAME_STEP_GUEST_ADDR, 4u);
        std::memcpy(&cur_abbab8, g_dw8_mem_base + DW8_FRAME_STEP_CUTSCENE_ADDR, 4u);
        int override_valid = 0;
        const uint32_t next_step = dw8_frame_step_gov_update(
            &b.frame_step_gov, frame_dur_ns, cur_ab9a90, cur_abbab8, &override_valid);
        if (override_valid && next_step != cur_ab9a90) {
            std::memcpy(g_dw8_mem_base + DW8_FRAME_STEP_GUEST_ADDR, &next_step, 4u);
        }
    }

    if (last_frame_ms > 50.0f && dw8_hitch_record) {
        dw8_hitch_event_t ev{};
        ev.ts_ns = pres_end_ns;
        ev.frame = frame_num;
        ev.dt_ms = last_frame_ms;
        ev.world_va = 0u;
        ev.col_va = 0u;
        ev.fdraws = static_cast<uint32_t>(b.frame_draw_count);
        ev.pso_misses_delta = static_cast<uint32_t>(b.telemetry.pso_misses - b.last_hitch_pso_misses);
        ev.vfs_bytes_delta = 0u;
        ev.drs_level = b.drs_level;
        ev.gpu_temp_mc = -1; /* Unknown telemetry source -> -1 (never fake 0) */
        ev.bat_temp_mc = -1;
        ev.telemetry_source = 3u; /* DEGRADED */
        dw8_hitch_record(&ev);
        b.last_hitch_pso_misses = b.telemetry.pso_misses;
    }
    b.frame_draw_count = 0u;

    b.telemetry.frames_presented++;
    b.monotonic_frame_counter++;
    b.scene_touched_this_frame = 0;
    b.composite_touched_this_frame = 0;
    b.cur_frame = (b.cur_frame + 1u) % DW8_VK_MAX_FRAMES_IN_FLIGHT;

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (g_combat_soak_post_present_drain_frames.load(std::memory_order_relaxed) > 0u) {
        g_combat_soak_post_present_drain_frames.fetch_sub(1u, std::memory_order_relaxed);
        dw8_combat_vk_drain_deferred_for_soak();
    }
#endif

    if (b.drs_sweep_active) {
        static constexpr int kSweepSeq[6] = {0, 1, 2, 3, 4, 0};
        const char *iv_env = std::getenv("DW8_DRS_SWEEP_INTERVAL");
        const uint32_t iv = (iv_env && iv_env[0]) ? std::max(1u, static_cast<uint32_t>(std::atoi(iv_env))) : 2u;
        if ((b.telemetry.frames_presented % iv) == 0ULL) {
            const size_t step = (static_cast<size_t>(b.telemetry.frames_presented / iv)) % 6u;
            const int next_lv = kSweepSeq[step];
            dw8_vk_set_drs_level(next_lv, 1);
            std::fprintf(stderr, "[vk_adreno][DRS_SWEEP] frame=%u drs_level=%d rt3d=%ux%u\n",
                         frame_num, b.drs_level, b.scene_width, b.scene_height);
        }
    }

    if (dw8_sched_on_frame_end_v2) {
        dw8_sched_on_frame_end_v2(frame_dur_ns, 0ULL, 0ULL, 60);
    }
#ifdef __ANDROID__
    if (b.telemetry.frames_presented == 1 || (b.telemetry.frames_presented % 60ULL) == 0ULL) {
        double fps = 0.0, p99_ms = 0.0;
        uint64_t frames = 0;
        if (dw8_sched_get_frame_metrics) {
            dw8_sched_get_frame_metrics(&fps, &p99_ms, &frames);
        }
        if (fps <= 0.0 && b.telemetry.last_frame_ms > 0.0) {
            fps = 1000.0 / b.telemetry.last_frame_ms;
            p99_ms = b.telemetry.last_frame_ms;
        }
        __android_log_print(ANDROID_LOG_INFO, "DW8Vk",
                            "frame=%llu fps=%.2f p99_ms=%.2f rt3d=%ux%u drs=%d pso_misses=%llu depth_dc=%llu dram_saved_mb=%.2f fdm=%d hot_recovery_ms=%.2f vuid=%llu",
                            static_cast<unsigned long long>(b.telemetry.frames_presented),
                            fps, p99_ms,
                            b.scene_width, b.scene_height, b.drs_level,
                            static_cast<unsigned long long>(b.telemetry.pso_misses),
                            static_cast<unsigned long long>(b.telemetry.transient_depth_dont_care_passes),
                            static_cast<double>(b.telemetry.dram_bw_saved_bytes) / (1024.0 * 1024.0),
                            b.telemetry.fdm_active,
                            b.telemetry.last_hot_recovery_ms,
                            static_cast<unsigned long long>(b.vuid_errors.load(std::memory_order_relaxed)));
    }
#endif
    return 1;
}

int dw8_vk_present(uint32_t dirty_src_rect, uint32_t dirty_dst_rect) {
    uint32_t fn = static_cast<uint32_t>(dw8::vk::backend().telemetry.frames_presented + 1ULL);
    return dw8_vk_present_frame(dirty_src_rect, dirty_dst_rect, fn);
}

int dw8_vk_set_render_target(uint32_t rt_index, uint32_t surf_id) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (rt_index < kMaxRenderTargets) {
        if (b.bound_rt[rt_index] != surf_id) {
            end_rendering_if_active(b);
            b.bound_rt[rt_index] = surf_id;
        }
        if (rt_index == 0u) {
            /* D3D9 spec: SetRenderTarget(0, rt) resets viewport to full RT dimensions */
            b.cur_vp_x = 0u;
            b.cur_vp_y = 0u;
            b.cur_vp_minz = 0.0f;
            b.cur_vp_maxz = 1.0f;
            if (surf_id == 0u) {
                b.cur_vp_w = b.guest_bb_w ? b.guest_bb_w : 1920u;
                b.cur_vp_h = b.guest_bb_h ? b.guest_bb_h : 1080u;
            } else if (surf_id != kNullSurfaceId) {
                auto it = b.textures.find(surf_id);
                if (it != b.textures.end() && it->second.width > 0u && it->second.height > 0u) {
                    b.cur_vp_w = it->second.guest_w ? it->second.guest_w : it->second.width;
                    b.cur_vp_h = it->second.guest_h ? it->second.guest_h : it->second.height;
                }
            } else if (b.bound_ds != 0u && b.bound_ds != kNullSurfaceId) {
                auto dit = b.textures.find(b.bound_ds);
                if (dit != b.textures.end() && dit->second.width > 0u && dit->second.height > 0u) {
                    b.cur_vp_w = dit->second.guest_w ? dit->second.guest_w : dit->second.width;
                    b.cur_vp_h = dit->second.guest_h ? dit->second.guest_h : dit->second.height;
                }
            }
        }
    }
    return 1;
}

int dw8_vk_set_depth_stencil(uint32_t ds_surf_id) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (b.bound_ds != ds_surf_id) {
        end_rendering_if_active(b);
        b.bound_ds = ds_surf_id;
    }
    return 1;
}

int dw8_vk_stretch_rect(uint32_t src_surf_id, const int32_t *src_rect,
                        uint32_t dst_surf_id, const int32_t *dst_rect,
                        uint32_t filter) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;
    if (src_surf_id == kNullSurfaceId || dst_surf_id == kNullSurfaceId) return 1;

    TextureObj *src = nullptr;
    TextureObj *dst = nullptr;
    if (src_surf_id == 0u) src = &b.scene_rt;
    else {
        auto it = b.textures.find(src_surf_id);
        if (it != b.textures.end()) src = &it->second;
    }
    if (dst_surf_id == 0u) {
        const bool ui_dst =
            rhi_cbs().is_ui_pass() ||
            (b.composite_touched_this_frame != 0) ||
            (is_rhw_decl_active(b) && b.render_states[7] == 0u && b.render_states[194] == 0u &&
             rhi_cbs().get_current_pass() != DW8_RHI_PASS_POST_EFFECT);
        dst = ui_dst ? &b.composite_rt : &b.scene_rt;
    } else {
        auto it = b.textures.find(dst_surf_id);
        if (it != b.textures.end()) dst = &it->second;
    }
    if (!src || !dst || src->image == VK_NULL_HANDLE || dst->image == VK_NULL_HANDLE) return 0;
    if (src == dst || src->is_depth || dst->is_depth) return 1;
    if (src->layout == VK_IMAGE_LAYOUT_UNDEFINED) return 1;

    end_rendering_if_active(b);
    VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
    if (dst == &b.composite_rt && b.scene_touched_this_frame && !b.composite_touched_this_frame &&
        b.scene_rt.image != VK_NULL_HANDLE && b.scene_rt.layout != VK_IMAGE_LAYOUT_UNDEFINED &&
        src != &b.scene_rt) {
        transition_image_barrier(b, cmd, b.scene_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.scene_rt.layout,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        b.scene_rt.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        transition_image_barrier(b, cmd, b.composite_rt.image, VK_IMAGE_ASPECT_COLOR_BIT, b.composite_rt.layout,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        b.composite_rt.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncBlitImagePayload rbp{};
            rbp.frame_idx = b.cur_frame;
            rbp.sx0 = 0; rbp.sy0 = 0;
            rbp.sw = static_cast<int32_t>(b.scene_rt.width);
            rbp.sh = static_cast<int32_t>(b.scene_rt.height);
            rbp.dx0 = 0; rbp.dy0 = 0;
            rbp.dw = static_cast<int32_t>(b.composite_rt.width);
            rbp.dh = static_cast<int32_t>(b.composite_rt.height);
            rbp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            rbp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            rbp.filter = 2u;
            rbp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.scene_rt.image));
            rbp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.composite_rt.image));
            enc_push_and_wake(b, ENC_OP_BLIT_IMAGE, &rbp, sizeof(rbp));
        } else {
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {static_cast<int32_t>(b.scene_rt.width), static_cast<int32_t>(b.scene_rt.height), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[0] = {0, 0, 0};
            blit.dstOffsets[1] = {static_cast<int32_t>(b.composite_rt.width), static_cast<int32_t>(b.composite_rt.height), 1};
            b.vk.pfn_vkCmdBlitImage(cmd, b.scene_rt.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    b.composite_rt.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &blit, VK_FILTER_LINEAR);
        }
        b.composite_touched_this_frame = 1;
    }
    if (dst == &b.scene_rt) b.scene_touched_this_frame = 1;
    if (dst == &b.composite_rt) b.composite_touched_this_frame = 1;

    transition_image_barrier(b, cmd, src->image, VK_IMAGE_ASPECT_COLOR_BIT, src->layout,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    src->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    transition_image_barrier(b, cmd, dst->image, VK_IMAGE_ASPECT_COLOR_BIT, dst->layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    dst->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    auto scale_rect = [](const TextureObj *t, const int32_t *r, int32_t &x0, int32_t &y0, int32_t &x1, int32_t &y1) {
        const int32_t iw = static_cast<int32_t>(t->width);
        const int32_t ih = static_cast<int32_t>(t->height);
        if (!r) { x0 = 0; y0 = 0; x1 = iw; y1 = ih; return; }
        const float gw = static_cast<float>(t->guest_w ? t->guest_w : t->width);
        const float gh = static_cast<float>(t->guest_h ? t->guest_h : t->height);
        const float sx = static_cast<float>(iw) / std::max(gw, 1.0f);
        const float sy = static_cast<float>(ih) / std::max(gh, 1.0f);
        x0 = std::max(0, std::min(iw, static_cast<int32_t>(std::lround(r[0] * sx))));
        y0 = std::max(0, std::min(ih, static_cast<int32_t>(std::lround(r[1] * sy))));
        x1 = std::max(x0, std::min(iw, static_cast<int32_t>(std::lround(r[2] * sx))));
        y1 = std::max(y0, std::min(ih, static_cast<int32_t>(std::lround(r[3] * sy))));
        if (x1 == x0 || y1 == y0) { x0 = 0; y0 = 0; x1 = iw; y1 = ih; }
    };
    int32_t sx0 = 0, sy0 = 0, sw = 0, sh = 0;
    int32_t dx0 = 0, dy0 = 0, dw = 0, dh = 0;
    scale_rect(src, src_rect, sx0, sy0, sw, sh);
    scale_rect(dst, dst_rect, dx0, dy0, dw, dh);

    if (b.enc_running.load(std::memory_order_acquire)) {
        EncBlitImagePayload bp{};
        bp.frame_idx = b.cur_frame;
        bp.sx0 = sx0; bp.sy0 = sy0; bp.sw = sw; bp.sh = sh;
        bp.dx0 = dx0; bp.dy0 = dy0; bp.dw = dw; bp.dh = dh;
        bp.src_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        bp.dst_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        bp.filter = filter;
        bp.src_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src->image));
        bp.dst_img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dst->image));
        enc_push_and_wake(b, ENC_OP_BLIT_IMAGE, &bp, sizeof(bp));
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[0] = {sx0, sy0, 0};
        blit.srcOffsets[1] = {sw, sh, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {dx0, dy0, 0};
        blit.dstOffsets[1] = {dw, dh, 1};
        b.vk.pfn_vkCmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                1, &blit, filter == 1u ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }

    transition_image_barrier(b, cmd, src->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    src->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    mark_color_rt_dirty_rect(*dst, dx0, dy0, dw, dh);
    return 1;
}

static bool ensure_rt_readback_buffers(dw8::vk::AdrenoBackend &b, dw8::vk::TextureObj &rt, uint32_t need_bytes) {
    using namespace dw8::vk;
    const uint32_t alloc_sz = std::max<uint32_t>((need_bytes + 63u) & ~63u, 64u);
    if (rt.rb_cap >= alloc_sz &&
        rt.rb_buf[0] != VK_NULL_HANDLE && rt.rb_ptr[0] != nullptr &&
        rt.rb_buf[1] != VK_NULL_HANDLE && rt.rb_ptr[1] != nullptr) {
        return true;
    }
    FrameSync &fs = b.frames[b.cur_frame];
    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        if (rt.rb_ptr[fi] != nullptr && rt.rb_mem[fi] != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, rt.rb_mem[fi]);
        }
        rt.rb_ptr[fi] = nullptr;
        if (rt.rb_buf[fi] != VK_NULL_HANDLE) fs.deferred_buffers.push_back(rt.rb_buf[fi]);
        if (rt.rb_mem[fi] != VK_NULL_HANDLE) fs.deferred_mems.push_back(rt.rb_mem[fi]);
        rt.rb_buf[fi] = VK_NULL_HANDLE;
        rt.rb_mem[fi] = VK_NULL_HANDLE;
        rt.rb_slot_valid[fi] = 0u;
    }
    rt.rb_cap = 0u;
    rt.rb_latest_submitted_slot = -1;
    rt.rb_latest_completed_slot = -1;

    const VkMemoryPropertyFlags want_cached =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkMemoryPropertyFlags want_coherent =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = alloc_sz;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &rt.rb_buf[fi]) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetBufferMemoryRequirements(b.device, rt.rb_buf[fi], &mr);
        uint32_t mti = UINT32_MAX;
        for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
            if (((mr.memoryTypeBits >> i) & 1u) &&
                (b.mem_props.memoryTypes[i].propertyFlags & want_cached) == want_cached) {
                mti = i;
                break;
            }
        }
        if (mti == UINT32_MAX) {
            for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
                if (((mr.memoryTypeBits >> i) & 1u) &&
                    (b.mem_props.memoryTypes[i].propertyFlags & want_coherent) == want_coherent) {
                    mti = i;
                    break;
                }
            }
        }
        if (mti == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mti;
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &rt.rb_mem[fi]) != VK_SUCCESS ||
            b.vk.pfn_vkBindBufferMemory(b.device, rt.rb_buf[fi], rt.rb_mem[fi], 0) != VK_SUCCESS ||
            b.vk.pfn_vkMapMemory(b.device, rt.rb_mem[fi], 0, alloc_sz, 0, &rt.rb_ptr[fi]) != VK_SUCCESS ||
            rt.rb_ptr[fi] == nullptr) {
            return false;
        }
        std::memset(rt.rb_ptr[fi], 0, alloc_sz);
    }
    rt.rb_cap = alloc_sz;
    return true;
}

int dw8_vk_get_render_target_data(uint32_t rt_surf_id, void *dst_pixels,
                                  uint32_t dst_pitch, uint32_t dst_w,
                                  uint32_t dst_h, uint32_t /*dst_d3d_fmt*/) {
    using namespace dw8::vk;
    if (!dst_pixels || dst_pitch == 0u || dst_w == 0u || dst_h == 0u || rt_surf_id == kNullSurfaceId) {
        return 0;
    }
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    TextureObj *rt = nullptr;
    if (rt_surf_id == 0u) {
        rt = &b.scene_rt;
    } else {
        auto it = b.textures.find(rt_surf_id);
        if (it != b.textures.end()) rt = &it->second;
    }
    if (!rt || rt->is_depth || rt->image == VK_NULL_HANDLE ||
        rt->width == 0u || rt->height == 0u || rt->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return 0;
    }

    uint32_t src_row_bytes = 0u, src_rows = 0u;
    const uint64_t src_slice_bytes = vk_fmt_level_bytes(rt->vk_fmt, rt->width, rt->height, 1u,
                                                        &src_row_bytes, &src_rows);
    if (src_slice_bytes == 0u || src_slice_bytes > 64ULL * 1024ULL * 1024ULL || src_row_bytes == 0u) {
        return 0;
    }
    if (!ensure_rt_readback_buffers(b, *rt, static_cast<uint32_t>(src_slice_bytes))) {
        return 0;
    }
    rt->rb_auto_stage = 1u;

    if (b.bench_cpu_only) {
        return 1;
    }

    /* For 1920x1200 DXVK 1:1 oracle captures (DW8_DXVK_ORACLE_1200P=1), execute a non-pool-resetting
     * same-frame readback whenever the target RT has unsubmitted updates so rapid 3D camera-cut
     * 1x1 R32F HDR auto-exposure ramps match DXVK without 1-frame exposure lag. */
    if (ops_env_truthy("DW8_DXVK_ORACLE_1200P") != 0 &&
        (rt->rb_dirty_in_open_cmd != 0u || rt->rb_latest_submitted_slot < 0)) {
        end_rendering_if_active(b);
        VkCommandBuffer cmd = ensure_frame_cmd_begun(b);
        const uint32_t slot = b.cur_frame;
        std::vector<TextureObj *> staged_rts;
        auto stage_sync_rt = [&](TextureObj &tx) {
            if (tx.is_depth || tx.image == VK_NULL_HANDLE ||
                tx.layout == VK_IMAGE_LAYOUT_UNDEFINED || tx.width == 0u || tx.height == 0u) {
                return;
            }
            const bool is_target = (&tx == rt);
            const bool small_color_rt = (tx.is_rt != 0 && tx.width <= 16u && tx.height <= 16u);
            if (!is_target &&
                !((tx.rb_dirty_in_open_cmd != 0u || tx.rb_latest_submitted_slot < 0) &&
                  (tx.rb_auto_stage != 0u || small_color_rt))) {
                return;
            }
            if (tx.rb_buf[slot] == VK_NULL_HANDLE) {
                uint32_t trb = 0u, trs = 0u;
                const uint64_t tsz = vk_fmt_level_bytes(tx.vk_fmt, tx.width, tx.height, 1u, &trb, &trs);
                if (tsz == 0u || tsz > 64ULL * 1024ULL * 1024ULL ||
                    !ensure_rt_readback_buffers(b, tx, static_cast<uint32_t>(tsz))) {
                    return;
                }
            }
            transition_image_barrier(b, cmd, tx.image, VK_IMAGE_ASPECT_COLOR_BIT, tx.layout,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            tx.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            if (b.enc_running.load(std::memory_order_acquire)) {
                EncCopyImgToBufPayload cp{};
                cp.frame_idx = slot;
                cp.w = tx.width;
                cp.h = tx.height;
                cp.img_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                cp.img_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tx.image));
                cp.buf_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tx.rb_buf[slot]));
                enc_push_and_wake(b, ENC_OP_COPY_IMG_TO_BUF, &cp, sizeof(cp));
            } else {
                VkBufferImageCopy bic{};
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bic.imageExtent = {tx.width, tx.height, 1};
                b.vk.pfn_vkCmdCopyImageToBuffer(cmd, tx.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                tx.rb_buf[slot], 1, &bic);
            }
            transition_image_barrier(b, cmd, tx.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT);
            tx.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            tx.rb_dirty_in_open_cmd = 0u;
            tx.rb_slot_valid[slot] = 1u;
            tx.rb_latest_submitted_slot = static_cast<int8_t>(slot);
            staged_rts.push_back(&tx);
        };
        stage_sync_rt(b.scene_rt);
        for (auto &kv : b.textures) {
            stage_sync_rt(kv.second);
        }

        flush_enc_worker(b);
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
            const uint32_t max_rb_waits =
                (b.phys_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 15u : 2u;
            wait_rc = VK_TIMEOUT;
            for (uint32_t wi = 0; wi < max_rb_waits && wait_rc == VK_TIMEOUT; ++wi) {
                wait_rc = b.vk.pfn_vkWaitForFences(b.device, 1, &fs.in_flight, VK_TRUE, kFenceTimeoutNs);
                if (wait_rc == VK_TIMEOUT && dw8_watchdog_heartbeat) {
                    dw8_watchdog_heartbeat(1);
                }
            }
        }

        VkCommandBuffer new_cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = fs.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        if (b.vk.pfn_vkAllocateCommandBuffers(b.device, &cbai, &new_cmd) == VK_SUCCESS &&
            new_cmd != VK_NULL_HANDLE) {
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

        if (wait_rc == VK_SUCCESS) {
            for (TextureObj *stx : staged_rts) {
                stx->rb_latest_completed_slot = static_cast<int8_t>(slot);
            }
        }
    }

    if (rt->rb_latest_submitted_slot < 0) {
        return 0;
    }

    int8_t read_slot = -1;
    if (ops_env_truthy("DW8_VK_ASYNC_READBACK") && rt->rb_latest_completed_slot >= 0) {
        read_slot = rt->rb_latest_completed_slot;
    } else {
        const uint32_t sub_slot = static_cast<uint32_t>(rt->rb_latest_submitted_slot);
        if (rt->rb_latest_completed_slot != rt->rb_latest_submitted_slot) {
            FrameSync &sfs = b.frames[sub_slot];
            const uint32_t max_rb_waits =
                (b.phys_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 15u : 2u;
            VkResult wr = VK_TIMEOUT;
            for (uint32_t wi = 0; wi < max_rb_waits && wr == VK_TIMEOUT; ++wi) {
                wr = b.vk.pfn_vkWaitForFences(b.device, 1, &sfs.in_flight, VK_TRUE, kFenceTimeoutNs);
                if (wr == VK_TIMEOUT && dw8_watchdog_heartbeat) {
                    dw8_watchdog_heartbeat(1);
                }
            }
            if (wr == VK_SUCCESS) {
                rt->rb_latest_completed_slot = static_cast<int8_t>(sub_slot);
            } else if (rt->rb_latest_completed_slot >= 0) {
                read_slot = rt->rb_latest_completed_slot;
            } else {
                return 0;
            }
        }
        if (read_slot < 0) {
            read_slot = rt->rb_latest_completed_slot;
        }
    }

    if (read_slot < 0 || read_slot >= static_cast<int8_t>(DW8_VK_MAX_FRAMES_IN_FLIGHT) ||
        rt->rb_ptr[read_slot] == nullptr) {
        return 0;
    }

    const uint8_t *src_base = static_cast<const uint8_t *>(rt->rb_ptr[read_slot]);
    uint8_t *dst_base = static_cast<uint8_t *>(dst_pixels);
    const uint32_t copy_rows = std::min<uint32_t>(src_rows ? src_rows : rt->height, dst_h);
    const uint32_t copy_row_bytes = std::min<uint32_t>(src_row_bytes, dst_pitch);
    for (uint32_t r = 0; r < copy_rows; ++r) {
        std::memcpy(dst_base + static_cast<size_t>(r) * dst_pitch,
                    src_base + static_cast<size_t>(r) * src_row_bytes,
                    copy_row_bytes);
    }
    return 1;
}

int dw8_vk_color_fill(uint32_t dst_surf_id, const int32_t *rect, uint32_t color_argb) {
    using namespace dw8::vk;
    if (dst_surf_id == kNullSurfaceId) return 1;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    uint32_t prev_rt0 = b.bound_rt[0];
    uint32_t saved_vpx = b.cur_vp_x, saved_vpy = b.cur_vp_y;
    uint32_t saved_vpw = b.cur_vp_w, saved_vph = b.cur_vp_h;
    float saved_minz = b.cur_vp_minz, saved_maxz = b.cur_vp_maxz;
    int saved_sc = b.scissor_enable;
    if (dst_surf_id != 0u) {
        dw8_vk_set_render_target(0u, dst_surf_id);
    } else {
        b.cur_vp_x = 0u;
        b.cur_vp_y = 0u;
        b.cur_vp_w = b.guest_bb_w ? b.guest_bb_w : b.scene_width;
        b.cur_vp_h = b.guest_bb_h ? b.guest_bb_h : b.scene_height;
    }
    b.scissor_enable = 0;
    int rc = dw8_vk_clear(rect ? 1u : 0u, rect, 1u, color_argb, 1.0f, 0u);
    if (dst_surf_id != 0u) dw8_vk_set_render_target(0u, prev_rt0);
    b.cur_vp_x = saved_vpx; b.cur_vp_y = saved_vpy;
    b.cur_vp_w = saved_vpw; b.cur_vp_h = saved_vph;
    b.cur_vp_minz = saved_minz; b.cur_vp_maxz = saved_maxz;
    b.scissor_enable = saved_sc;
    return rc;
}

int dw8_vk_set_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h, float min_z, float max_z) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    b.cur_vp_x = x;
    b.cur_vp_y = y;
    b.cur_vp_w = w ? w : b.scene_width;
    b.cur_vp_h = h ? h : b.scene_height;
    b.cur_vp_minz = min_z;
    b.cur_vp_maxz = max_z;
    return 1;
}

int dw8_vk_set_scissor(int enable, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (enable >= 0) b.scissor_enable = enable ? 1 : 0;
    b.cur_scissor = {{left, top}, {static_cast<uint32_t>(std::max(0, right - left)),
                                   static_cast<uint32_t>(std::max(0, bottom - top))}};
    return 1;
}

int dw8_vk_set_scissor_enable(int enable) {
    using namespace dw8::vk;
    backend().scissor_enable = enable ? 1 : 0;
    return 1;
}

int dw8_vk_set_clip_plane(uint32_t idx, const float *plane) {
    using namespace dw8::vk;
    if (idx >= 6u || !plane) return 0;
    AdrenoBackend &b = backend();
    std::memcpy(b.clip_planes[idx], plane, 4u * sizeof(float));
    b.clip_planes_dirty = 1;
    return 1;
}

int dw8_vk_set_render_state(uint32_t state, uint32_t value) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (state < 256u) b.render_states[state] = value;
    if (state == 24u /* ALPHAREF */) {
        b.push_consts.ps_alpha_ref = (value & 0xFFu) / 255.0f;
    }
    return 1;
}

int dw8_vk_set_texture_stage_state(uint32_t stage, uint32_t type, uint32_t value) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (stage < 8u && type < 36u) b.tss_states[stage][type] = value;
    return 1;
}

int dw8_vk_set_sampler_state(uint32_t stage, uint32_t type, uint32_t value) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (type >= 16u) return 1;
    if (stage == 256u) {
        b.dmap_sampler_states[type] = value;
        return 1;
    }
    int slot = map_d3d_sampler_stage(stage);
    if (slot >= 0) b.sampler_states[slot][type] = value;
    return 1;
}

int dw8_vk_set_gamma_ramp(uint32_t /*flags*/, const uint16_t *ramp_3x256) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!ramp_3x256) {
        reset_gamma_ramp_identity(b);
        return 1;
    }
    std::memcpy(b.gamma_ramp, ramp_3x256, sizeof(b.gamma_ramp));
    bool ident = true;
    for (uint32_t ch = 0; ch < 3u && ident; ++ch) {
        for (uint32_t i = 0; i < 256u; ++i) {
            /* Accept both canonical D3D9 identity ramps: i*257 (0..65535) and i<<8 (0..65280, <=1 8-bit LSB) */
            const int diff = static_cast<int>(b.gamma_ramp[ch][i]) - static_cast<int>(i * 257u);
            if (diff < -256 || diff > 256) {
                ident = false;
                break;
            }
        }
    }
    b.gamma_is_identity = ident ? 1 : 0;
    b.gamma_lut_dirty = 1;
    return 1;
}

float dw8_vk_depth_bias_scale_for_format(uint32_t vk_depth_format) {
    switch (static_cast<VkFormat>(vk_depth_format)) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D16_UNORM_S8_UINT:
        return 65536.0f;    /* 2^16 */
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return 8388608.0f;  /* 2^23 */
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    default:
        return 16777216.0f; /* 2^24 */
    }
}

int dw8_vk_set_transform(uint32_t state_type, const float *mat4x4) {
    using namespace dw8::vk;
    float fixed[16];
    if (rhi_cbs().on_set_transform(state_type, mat4x4, fixed)) {
        /* FFP projection override only applies to FFP fallback c0..c3 when no SM3.0 VS is bound */
        if (backend().bound_vs == 0u) {
            rhi_cbs().const_set_vs_f(0, fixed, 4);
        }
    }
    return 1;
}

static uint32_t calc_full_mip_count(uint32_t w, uint32_t h) {
    uint32_t dim = std::max(w, h);
    uint32_t m = 1u;
    while (dim > 1u) {
        dim >>= 1;
        m++;
    }
    return m;
}

static uint32_t calc_full_mip_count_3d(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t dim = std::max(std::max(w, h), d);
    uint32_t m = 1u;
    while (dim > 1u) {
        dim >>= 1;
        m++;
    }
    return m;
}

static void decode_bc4_block(const uint8_t *blk, uint8_t out_vals[16]) {
    uint8_t pal[8]{};
    pal[0] = blk[0];
    pal[1] = blk[1];
    if (pal[0] > pal[1]) {
        for (int k = 1; k <= 6; ++k) {
            pal[k + 1] = static_cast<uint8_t>(((7 - k) * pal[0] + k * pal[1] + 3) / 7);
        }
    } else {
        for (int k = 1; k <= 4; ++k) {
            pal[k + 1] = static_cast<uint8_t>(((5 - k) * pal[0] + k * pal[1] + 2) / 5);
        }
        pal[6] = 0u;
        pal[7] = 255u;
    }
    uint64_t idx = 0;
    for (int k = 0; k < 6; ++k) {
        idx |= (static_cast<uint64_t>(blk[2 + k]) << (k * 8));
    }
    for (uint32_t pi = 0; pi < 16u; ++pi) {
        out_vals[pi] = pal[(idx >> (pi * 3u)) & 7u];
    }
}

static void stage_d3d9_slice_to_vk(uint8_t *dst, uint32_t dst_row_bytes, uint32_t dst_rows,
                                   VkFormat dst_vk_fmt, const uint8_t *src, uint32_t src_pitch,
                                   uint32_t w, uint32_t h, uint32_t eff_fmt) {
    using namespace dw8::vk;
    const dw8_d3d9_fmt_info_t *sinfo = dw8_d3d9_fmt_lookup(eff_fmt);

    /* 1. Native Vulkan BC1-5 raw 4x4 block upload (DW8_VK_NATIVE_BC=1) */
    if (is_bc_vk_format(dst_vk_fmt)) {
        const uint32_t eff_sp = src_pitch ? src_pitch : dst_row_bytes;
        const uint32_t cbytes = std::min(dst_row_bytes, eff_sp);
        for (uint32_t by = 0; by < dst_rows; ++by) {
            uint8_t *drow = dst + static_cast<size_t>(by) * dst_row_bytes;
            std::memcpy(drow, src + static_cast<size_t>(by) * eff_sp, cbytes);
            if (cbytes < dst_row_bytes) {
                std::memset(drow + cbytes, 0, dst_row_bytes - cbytes);
            }
        }
        return;
    }

    /* 2. CPU soft-decode BC1-5 -> BGRA8 fallback (DW8_VK_NATIVE_BC=0 or 3D BC fallback) */
    const bool is_dxt1 = (eff_fmt == DW8_D3DFMT_DXT1);
    const bool is_dxt3 = (eff_fmt == DW8_D3DFMT_DXT2 || eff_fmt == DW8_D3DFMT_DXT3);
    const bool is_dxt5 = (eff_fmt == DW8_D3DFMT_DXT4 || eff_fmt == DW8_D3DFMT_DXT5);
    const bool is_ati1 = (eff_fmt == DW8_D3DFMT_ATI1);
    const bool is_ati2 = (eff_fmt == DW8_D3DFMT_ATI2);

    if (is_dxt1 || is_dxt3 || is_dxt5) {
        const uint32_t bx_cnt = (w + 3u) / 4u;
        const uint32_t by_cnt = (h + 3u) / 4u;
        const uint32_t blk_sz = is_dxt1 ? 8u : 16u;
        const uint32_t blk_pitch = src_pitch ? src_pitch : (bx_cnt * blk_sz);
        auto rgb565_to_888 = [](uint16_t c, uint8_t &r, uint8_t &g, uint8_t &bl) {
            r  = static_cast<uint8_t>(((c >> 11) & 31u) * 255u / 31u);
            g  = static_cast<uint8_t>(((c >> 5)  & 63u) * 255u / 63u);
            bl = static_cast<uint8_t>((c         & 31u) * 255u / 31u);
        };
        for (uint32_t by = 0; by < by_cnt; ++by) {
            for (uint32_t bx = 0; bx < bx_cnt; ++bx) {
                const uint8_t *blk = src + static_cast<size_t>(by) * blk_pitch + static_cast<size_t>(bx) * blk_sz;
                const uint8_t *cblk = is_dxt1 ? blk : (blk + 8);
                uint16_t c0 = static_cast<uint16_t>(cblk[0] | (cblk[1] << 8));
                uint16_t c1 = static_cast<uint16_t>(cblk[2] | (cblk[3] << 8));
                uint32_t cidx = static_cast<uint32_t>(cblk[4]) |
                                (static_cast<uint32_t>(cblk[5]) << 8) |
                                (static_cast<uint32_t>(cblk[6]) << 16) |
                                (static_cast<uint32_t>(cblk[7]) << 24);
                uint8_t pal[4][4]{};
                rgb565_to_888(c0, pal[0][2], pal[0][1], pal[0][0]); pal[0][3] = 255u;
                rgb565_to_888(c1, pal[1][2], pal[1][1], pal[1][0]); pal[1][3] = 255u;
                if (!is_dxt1 || c0 > c1) {
                    for (int ch = 0; ch < 3; ++ch) {
                        pal[2][ch] = static_cast<uint8_t>((2 * pal[0][ch] + pal[1][ch] + 1) / 3);
                        pal[3][ch] = static_cast<uint8_t>((pal[0][ch] + 2 * pal[1][ch] + 1) / 3);
                    }
                    pal[2][3] = 255u; pal[3][3] = 255u;
                } else {
                    for (int ch = 0; ch < 3; ++ch) {
                        pal[2][ch] = static_cast<uint8_t>((pal[0][ch] + pal[1][ch]) / 2);
                        pal[3][ch] = 0u;
                    }
                    pal[2][3] = 255u; pal[3][3] = 0u;
                }
                uint8_t dxt5_a[16]{};
                if (is_dxt5) {
                    decode_bc4_block(blk, dxt5_a);
                }
                for (uint32_t py = 0; py < 4u; ++py) {
                    uint32_t yy = by * 4u + py;
                    if (yy >= h) break;
                    for (uint32_t px = 0; px < 4u; ++px) {
                        uint32_t xx = bx * 4u + px;
                        if (xx >= w) break;
                        uint32_t pi = py * 4u + px;
                        uint32_t ci = (cidx >> (pi * 2u)) & 3u;
                        uint8_t *outp = dst + (static_cast<size_t>(yy) * w + xx) * 4u;
                        outp[0] = pal[ci][0];
                        outp[1] = pal[ci][1];
                        outp[2] = pal[ci][2];
                        if (is_dxt1) {
                            outp[3] = pal[ci][3];
                        } else if (is_dxt3) {
                            uint8_t a4 = (blk[pi >> 1] >> ((pi & 1u) * 4u)) & 0xFu;
                            outp[3] = static_cast<uint8_t>(a4 * 17u);
                        } else {
                            outp[3] = dxt5_a[pi];
                        }
                    }
                }
            }
        }
        return;
    }

    if (is_ati1 || is_ati2) {
        const uint32_t bx_cnt = (w + 3u) / 4u;
        const uint32_t by_cnt = (h + 3u) / 4u;
        const uint32_t blk_sz = is_ati1 ? 8u : 16u;
        const uint32_t blk_pitch = src_pitch ? src_pitch : (bx_cnt * blk_sz);
        for (uint32_t by = 0; by < by_cnt; ++by) {
            for (uint32_t bx = 0; bx < bx_cnt; ++bx) {
                const uint8_t *blk = src + static_cast<size_t>(by) * blk_pitch + static_cast<size_t>(bx) * blk_sz;
                uint8_t ch0[16]{};
                uint8_t ch1[16]{};
                decode_bc4_block(blk, ch0);
                if (is_ati2) decode_bc4_block(blk + 8, ch1);
                for (uint32_t py = 0; py < 4u; ++py) {
                    uint32_t yy = by * 4u + py;
                    if (yy >= h) break;
                    for (uint32_t px = 0; px < 4u; ++px) {
                        uint32_t xx = bx * 4u + px;
                        if (xx >= w) break;
                        uint32_t pi = py * 4u + px;
                        uint8_t *outp = dst + (static_cast<size_t>(yy) * w + xx) * 4u;
                        if (is_ati1) {
                            /* D3D9 ATI1 / BC4 -> (R=ch0, G=0, B=0, A=255) in BGRA8 */
                            outp[0] = 0u;
                            outp[1] = 0u;
                            outp[2] = ch0[pi];
                            outp[3] = 255u;
                        } else {
                            /* D3D9 ATI2 / 3Dc: block0 = Green (Y), block1 = Red (X), B=255, A=255 */
                            outp[0] = 255u;
                            outp[1] = ch0[pi];
                            outp[2] = ch1[pi];
                            outp[3] = 255u;
                        }
                    }
                }
            }
        }
        return;
    }

    /* 3. Unpack 1/2/3-byte D3D9 formats whose Vulkan format fell back to B8G8R8A8_UNORM */
    if (dst_vk_fmt == VK_FORMAT_B8G8R8A8_UNORM && sinfo && !sinfo->is_bc && sinfo->block_bytes != 4u) {
        const uint32_t sbpp = sinfo->block_bytes ? sinfo->block_bytes : 4u;
        const uint32_t eff_sp = src_pitch ? src_pitch : (w * sbpp);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *srow = src + static_cast<size_t>(y) * eff_sp;
            uint8_t *drow = dst + static_cast<size_t>(y) * dst_row_bytes;
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t *p = srow + static_cast<size_t>(x) * sbpp;
                uint8_t *op = drow + static_cast<size_t>(x) * 4u;
                switch (eff_fmt) {
                case DW8_D3DFMT_R8G8B8: /* 20: 24-bit BGR -> BGRA8 */
                    op[0] = p[0]; op[1] = p[1]; op[2] = p[2]; op[3] = 255u;
                    break;
                case DW8_D3DFMT_R3G3B2: { /* 27: 1B R3G3B2 */
                    uint8_t v = p[0];
                    op[0] = static_cast<uint8_t>((v & 3u) * 85u);
                    op[1] = static_cast<uint8_t>(((v >> 2) & 7u) * 255u / 7u);
                    op[2] = static_cast<uint8_t>(((v >> 5) & 7u) * 255u / 7u);
                    op[3] = 255u;
                    break;
                }
                case DW8_D3DFMT_A8R3G3B2: { /* 29: 2B [R3G3B2, A8] */
                    uint8_t v = p[0];
                    op[0] = static_cast<uint8_t>((v & 3u) * 85u);
                    op[1] = static_cast<uint8_t>(((v >> 2) & 7u) * 255u / 7u);
                    op[2] = static_cast<uint8_t>(((v >> 5) & 7u) * 255u / 7u);
                    op[3] = p[1];
                    break;
                }
                case DW8_D3DFMT_A4R4G4B4:
                case DW8_D3DFMT_X4R4G4B4: { /* 26/30: 2B 0xARGB / 0xXRGB */
                    uint16_t u = static_cast<uint16_t>(p[0] | (p[1] << 8));
                    op[0] = static_cast<uint8_t>((u & 0xFu) * 17u);
                    op[1] = static_cast<uint8_t>(((u >> 4) & 0xFu) * 17u);
                    op[2] = static_cast<uint8_t>(((u >> 8) & 0xFu) * 17u);
                    op[3] = (eff_fmt == DW8_D3DFMT_X4R4G4B4) ? 255u : static_cast<uint8_t>(((u >> 12) & 0xFu) * 17u);
                    break;
                }
                case DW8_D3DFMT_A8P8: /* 40: 2B [P8, A8] */
                    op[0] = p[0]; op[1] = p[0]; op[2] = p[0]; op[3] = p[1];
                    break;
                case DW8_D3DFMT_A4L4: { /* 52: 1B 0xAL */
                    uint8_t l = static_cast<uint8_t>((p[0] & 0xFu) * 17u);
                    uint8_t a = static_cast<uint8_t>(((p[0] >> 4) & 0xFu) * 17u);
                    op[0] = l; op[1] = l; op[2] = l; op[3] = a;
                    break;
                }
                case DW8_D3DFMT_L6V5U5: { /* 61: 2B */
                    uint16_t u = static_cast<uint16_t>(p[0] | (p[1] << 8));
                    op[0] = static_cast<uint8_t>(((u >> 10) & 0x3Fu) * 255u / 63u);
                    op[1] = static_cast<uint8_t>(((u >> 5) & 0x1Fu) * 255u / 31u);
                    op[2] = static_cast<uint8_t>((u & 0x1Fu) * 255u / 31u);
                    op[3] = 255u;
                    break;
                }
                case DW8_D3DFMT_A8:
                    op[0] = 0u; op[1] = 0u; op[2] = 0u; op[3] = p[0];
                    break;
                case DW8_D3DFMT_P8:
                case DW8_D3DFMT_L8:
                    op[0] = p[0]; op[1] = p[0]; op[2] = p[0]; op[3] = 255u;
                    break;
                default:
                    std::memset(op, 0, 4u);
                    std::memcpy(op, p, std::min<uint32_t>(4u, sbpp));
                    if (sbpp < 4u) op[3] = 255u;
                    break;
                }
            }
        }
        return;
    }

    /* 4. Direct 1:1 uncompressed format row copy (incl. R16F=2B, G16R16F=4B, G32R32F=8B, Q16W16V16U16=8B, CxV8U8=2B) */
    const uint32_t eff_sp = src_pitch ? src_pitch : dst_row_bytes;
    const uint32_t copy_bytes = std::min(dst_row_bytes, eff_sp);
    for (uint32_t y = 0; y < dst_rows; ++y) {
        uint8_t *drow = dst + static_cast<size_t>(y) * dst_row_bytes;
        std::memcpy(drow, src + static_cast<size_t>(y) * eff_sp, copy_bytes);
        if (copy_bytes < dst_row_bytes) {
            std::memset(drow + copy_bytes, 0, dst_row_bytes - copy_bytes);
        }
    }
}

static void record_texture_mip_shadow(dw8::vk::TextureObj &tex, uint32_t level, uint32_t layer,
                                      uint32_t w, uint32_t h, uint32_t d,
                                      const uint8_t *data, uint32_t total_bytes) {
    if (tex.is_rt || tex.is_depth || !data || total_bytes == 0u) return;
#if defined(__linux__) && defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8::vk::g_combat_soak_mmap_shadows.load(std::memory_order_relaxed) != 0 &&
        tex.id != 0u && total_bytes >= 4096u) {
        tex.shadow_w = w;
        tex.shadow_h = h;
        tex.shadow_d = d ? d : 1u;
        dw8::vk::dw8_combat_store_tex_mmap_shadow(tex.id, level, layer, data, total_bytes);
        return;
    }
#endif
    if (level == 0u) {
        const uint32_t min_layers = std::max<uint32_t>(tex.array_layers ? tex.array_layers : 1u, layer + 1u);
        if (tex.shadow_layers.size() < min_layers) {
            tex.shadow_layers.resize(min_layers);
        }
        tex.shadow_w = w;
        tex.shadow_h = h;
        tex.shadow_d = d ? d : 1u;
        tex.shadow_bpp = tex.is_native_bc
                             ? 0u
                             : static_cast<uint32_t>(dw8::vk::vk_fmt_level_bytes(tex.vk_fmt, 1u, 1u, 1u));
        tex.shadow_layers[layer].assign(data, data + total_bytes);
        return;
    }
    for (auto &sm : tex.shadow_extra_mips) {
        if (sm.level == level && sm.layer == layer) {
            sm.w = w;
            sm.h = h;
            sm.d = d ? d : 1u;
            sm.bytes.assign(data, data + total_bytes);
            return;
        }
    }
    dw8::vk::ShadowMipSlice ns{};
    ns.level = level;
    ns.layer = layer;
    ns.w = w;
    ns.h = h;
    ns.d = d ? d : 1u;
    ns.bytes.assign(data, data + total_bytes);
    tex.shadow_extra_mips.push_back(std::move(ns));
}

int dw8_vk_create_texture(uint32_t tex_id, uint32_t w, uint32_t h, uint32_t levels,
                          uint32_t usage, uint32_t d3d_fmt, uint32_t /*pool*/) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    if (auto prev = b.textures.find(tex_id); prev != b.textures.end()) {
        queue_deferred_destroy_tex(b, prev->second);
        prev->second = TextureObj{};
    }
    TextureObj &tex = b.textures[tex_id];
    tex.id = tex_id;
    tex.d3d_fmt = d3d_fmt;
    const uint32_t req_w = w ? w : 1u;
    const uint32_t req_h = h ? h : 1u;
    tex.guest_w = req_w;
    tex.guest_h = req_h;
    tex.orig_w = req_w;
    tex.orig_h = req_h;

    int is_depth = 0;
    VkFormat vk_fmt = d3d_to_vk_format_dim(d3d_fmt, &is_depth, false);
    tex.is_depth = is_depth;
    tex.is_depth_sampled = (is_depth && is_depth_texture_format(d3d_fmt)) ? 1u : 0u;
    tex.is_rt = (usage & 1u) ? 1 : 0;
    tex.is_native_bc = (!is_depth && !tex.is_rt && is_bc_vk_format(vk_fmt)) ? 1u : 0u;

    uint32_t alloc_w = req_w;
    uint32_t alloc_h = req_h;
    bool prom_rt = false, prom_sh = false;
    compute_promoted_rt_dims(b, req_w, req_h, tex.is_rt, is_depth, alloc_w, alloc_h, prom_rt, prom_sh);
    tex.is_promoted_rt = prom_rt ? 1u : 0u;
    tex.is_promoted_shadow = prom_sh ? 1u : 0u;

    if (!is_depth && !tex.is_rt) {
        const uint32_t full_mips = calc_full_mip_count(alloc_w, alloc_h);
        tex.levels = (levels == 0u) ? full_mips : std::min(levels, full_mips);
    } else {
        tex.levels = 1u;
    }

    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (is_depth) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (tex.is_rt) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    VkImageCreateFlags cflags = (!is_depth && srgb_counterpart_format(vk_fmt) != VK_FORMAT_UNDEFINED)
                                    ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
    VkImageAspectFlags asp = is_depth ? vk_depth_aspect_for_format(vk_fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
    allocate_image_with_tile_fallback(tex, cflags, u, alloc_w, alloc_h, vk_fmt, asp);
    return (tex.image != VK_NULL_HANDLE) ? 1 : 0;
}

int dw8_vk_upload_texture_level(uint32_t tex_id, uint32_t level, const void *pixels,
                                uint32_t src_pitch, uint32_t w, uint32_t h, uint32_t d3d_fmt) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || !pixels || !b.dma_ring_ptr) return 0;

    auto it = b.textures.find(tex_id);
    if (it == b.textures.end() || it->second.image == VK_NULL_HANDLE || it->second.is_depth) return 0;
    TextureObj &tex = it->second;
    if (level >= tex.levels) return 1;

    const uint32_t mip_w = std::max(1u, tex.width >> level);
    const uint32_t mip_h = std::max(1u, tex.height >> level);
    w = std::min(w ? w : mip_w, mip_w);
    h = std::min(h ? h : mip_h, mip_h);
    if (w == 0 || h == 0) return 0;

    const uint32_t eff_fmt = d3d_fmt ? d3d_fmt : tex.d3d_fmt;
    const bool is_bc = (tex.is_native_bc != 0u) || is_bc_vk_format(tex.vk_fmt);
    if (is_bc) {
        if (w < mip_w && (w & 3u) != 0u) w = std::min(mip_w, (w + 3u) & ~3u);
        if (h < mip_h && (h & 3u) != 0u) h = std::min(mip_h, (h + 3u) & ~3u);
    }

    uint32_t dst_row_bytes = 0u;
    uint32_t dst_rows = 0u;
    /* Strict 4x4 block math ((w+3)/4)*((h+3)/4)*block_bytes for native BC1-5, exact Bpp for R16F=2B, G16R16F=4B, RG32F=8B */
    const uint64_t total_bytes64 = vk_fmt_level_bytes(tex.vk_fmt, w, h, 1u, &dst_row_bytes, &dst_rows);
    if (total_bytes64 == 0ULL || total_bytes64 > DW8_VK_DMA_RING_BYTES) return 0;
    const uint32_t total_bytes = static_cast<uint32_t>(total_bytes64);

    if (b.dma_ring_cursor + total_bytes > DW8_VK_DMA_RING_BYTES) b.dma_ring_cursor = 0;
    const uint32_t off = b.dma_ring_cursor;

    stage_d3d9_slice_to_vk(b.dma_ring_ptr + off, dst_row_bytes, dst_rows, tex.vk_fmt,
                           static_cast<const uint8_t *>(pixels), src_pitch, w, h, eff_fmt);

    /* Save mip shadow for DEVICE_LOST recreation (4x4 block-sized for native BC1-5!) */
    record_texture_mip_shadow(tex, level, 0u, w, h, 1u, b.dma_ring_ptr + off, total_bytes);

    b.dma_ring_cursor = (off + total_bytes + 255u) & ~255u;

    std::vector<VkBufferImageCopy> copies;
    copies.reserve(tex.levels);
    VkBufferImageCopy bic0{};
    bic0.bufferOffset = off;
    bic0.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    bic0.imageExtent = {w, h, 1};
    copies.push_back(bic0);

    /* Seed levels 1..N-1 with 2x2 box-filtered fallback mips ONLY for uncompressed 4-Bpp textures
     * (strictly disabled for native BC textures per RT-08). */
    const uint32_t uncomp_bpp = is_bc ? 0u : static_cast<uint32_t>(vk_fmt_level_bytes(tex.vk_fmt, 1u, 1u, 1u));
    if (!is_bc && level == 0u && tex.levels > 1u && (tex.uploaded_mip_mask & ~1u) == 0u && uncomp_bpp == 4u) {
        uint32_t prev_off = off;
        uint32_t prev_w = w;
        uint32_t prev_h = h;
        for (uint32_t m = 1u; m < tex.levels; ++m) {
            const uint32_t mw = std::max(1u, prev_w >> 1);
            const uint32_t mh = std::max(1u, prev_h >> 1);
            const uint32_t mbytes = mw * mh * 4u;
            if (b.dma_ring_cursor + mbytes > DW8_VK_DMA_RING_BYTES) break;
            const uint32_t moff = b.dma_ring_cursor;
            const uint8_t *psrc = b.dma_ring_ptr + prev_off;
            uint8_t *mdst = b.dma_ring_ptr + moff;
            for (uint32_t y = 0; y < mh; ++y) {
                const uint32_t y0 = std::min(y * 2u, prev_h - 1u);
                const uint32_t y1 = std::min(y * 2u + 1u, prev_h - 1u);
                for (uint32_t x = 0; x < mw; ++x) {
                    const uint32_t x0 = std::min(x * 2u, prev_w - 1u);
                    const uint32_t x1 = std::min(x * 2u + 1u, prev_w - 1u);
                    const uint8_t *p00 = psrc + (y0 * prev_w + x0) * 4u;
                    const uint8_t *p10 = psrc + (y0 * prev_w + x1) * 4u;
                    const uint8_t *p01 = psrc + (y1 * prev_w + x0) * 4u;
                    const uint8_t *p11 = psrc + (y1 * prev_w + x1) * 4u;
                    uint8_t *op = mdst + (y * mw + x) * 4u;
                    op[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2);
                    op[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2);
                    op[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2);
                    op[3] = static_cast<uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
                }
            }
            VkBufferImageCopy mbic{};
            mbic.bufferOffset = moff;
            mbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
            mbic.imageExtent = {mw, mh, 1};
            copies.push_back(mbic);
            if (m < 32u) tex.uploaded_mip_mask |= (1u << m);
            b.dma_ring_cursor = (moff + mbytes + 255u) & ~255u;
            prev_off = moff;
            prev_w = mw;
            prev_h = mh;
        }
    }
    if (level < 32u) tex.uploaded_mip_mask |= (1u << level);
    refresh_texture_view_mip_clamp(b, tex);

    if (b.rendering_active) end_rendering_if_active(b);
    flush_enc_worker(b);
    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);

    transition_image_barrier(b, b.xfer_cmd, tex.image, VK_IMAGE_ASPECT_COLOR_BIT, tex.layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    static_cast<uint32_t>(copies.size()), copies.data());

    /* QFOT release barrier: strictly VK_PIPELINE_STAGE_2_TRANSFER_BIT, zero Graphics bits */
    VkImageMemoryBarrier2 rel{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    rel.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    rel.dstStageMask = b.has_dedicated_xfer_qf ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.dstAccessMask = 0;
    rel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    rel.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rel.srcQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.xfer_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.dstQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.gfx_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.image = tex.image;
    rel.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &rel;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di);

    b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);
    uint64_t sig_val = ++b.dma_timeline_val;
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = b.xfer_cmd;
    VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    sig.semaphore = b.dma_timeline_sem;
    sig.value = sig_val;
    sig.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1;
    si2.pCommandBufferInfos = &cbsi;
    si2.signalSemaphoreInfoCount = 1;
    si2.pSignalSemaphoreInfos = &sig;
    b.vk.pfn_vkQueueSubmit2(b.xfer_queue, 1, &si2, VK_NULL_HANDLE);

    VkSemaphoreWaitInfo swi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    swi.semaphoreCount = 1;
    swi.pSemaphores = &b.dma_timeline_sem;
    swi.pValues = &sig_val;
    b.vk.pfn_vkWaitSemaphores(b.device, &swi, kFenceTimeoutNs);

    /* Matching QF[1] -> QF[0] QFOT acquire barrier on gfx_cmd synchronized via dma_timeline_sem */
    if (b.has_dedicated_xfer_qf) {
        VkCommandBuffer gcmd = ensure_frame_cmd_begun(b);
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncImgBarrierPayload acq{};
            acq.frame_idx = b.cur_frame;
            acq.src_qf = b.xfer_qf;
            acq.dst_qf = b.gfx_qf;
            acq.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            acq.old_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            acq.new_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            acq.base_layer = 0u;
            acq.layer_count = 1u;
            acq.image_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex.image));
            acq.src_stage = VK_PIPELINE_STAGE_2_NONE;
            acq.src_access = 0u;
            acq.dst_stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            acq.dst_access = VK_ACCESS_2_SHADER_READ_BIT;
            enc_push_and_wake(b, ENC_OP_IMG_BARRIER, &acq, sizeof(acq));
        } else {
            VkImageMemoryBarrier2 acq{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            acq.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            acq.srcAccessMask = 0;
            acq.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            acq.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            acq.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            acq.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            acq.srcQueueFamilyIndex = b.xfer_qf;
            acq.dstQueueFamilyIndex = b.gfx_qf;
            acq.image = tex.image;
            acq.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
            VkDependencyInfo di_acq{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di_acq.imageMemoryBarrierCount = 1;
            di_acq.pImageMemoryBarriers = &acq;
            b.vk.pfn_vkCmdPipelineBarrier2(gcmd, &di_acq);
        }
        b.pending_dma_wait_val = std::max(b.pending_dma_wait_val, sig_val);
    }
    tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return 1;
}

int dw8_vk_create_cube_texture(uint32_t tex_id, uint32_t edge, uint32_t levels,
                               uint32_t usage, uint32_t d3d_fmt, uint32_t /*pool*/) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    if (auto prev = b.textures.find(tex_id); prev != b.textures.end()) {
        queue_deferred_destroy_tex(b, prev->second);
        prev->second = TextureObj{};
    }
    TextureObj &tex = b.textures[tex_id];
    tex.id = tex_id;
    tex.d3d_fmt = d3d_fmt;
    tex.is_cube = 1;
    tex.array_layers = 6u;
    const uint32_t e = edge ? edge : 1u;
    tex.guest_w = e;
    tex.guest_h = e;

    int is_depth = 0;
    VkFormat vk_fmt = d3d_to_vk_format_dim(d3d_fmt, &is_depth, false);
    tex.is_depth = is_depth;
    tex.is_rt = (usage & 1u) ? 1 : 0;
    tex.is_native_bc = (!is_depth && !tex.is_rt && is_bc_vk_format(vk_fmt)) ? 1u : 0u;
    if (!is_depth && !tex.is_rt) {
        const uint32_t full_mips = calc_full_mip_count(e, e);
        tex.levels = (levels == 0u) ? full_mips : std::min(levels, full_mips);
    } else {
        tex.levels = 1u;
    }

    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (is_depth) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (tex.is_rt) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    VkImageCreateFlags cflags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (!is_depth && srgb_counterpart_format(vk_fmt) != VK_FORMAT_UNDEFINED) {
        cflags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    VkImageAspectFlags asp = is_depth ? vk_depth_aspect_for_format(vk_fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
    allocate_image_with_tile_fallback(tex, cflags, u, e, e, vk_fmt, asp, 1u, 6u,
                                      VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE);
    return (tex.image != VK_NULL_HANDLE) ? 1 : 0;
}

int dw8_vk_upload_cube_face(uint32_t tex_id, uint32_t face, uint32_t level, const void *pixels,
                            uint32_t src_pitch, uint32_t w, uint32_t h, uint32_t d3d_fmt) {
    using namespace dw8::vk;
    if (face >= 6u) return 1;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || !pixels || !b.dma_ring_ptr) return 0;

    auto it = b.textures.find(tex_id);
    if (it == b.textures.end() || it->second.image == VK_NULL_HANDLE || !it->second.is_cube) return 0;
    TextureObj &tex = it->second;
    if (level >= tex.levels) return 1;
    const uint32_t mip_w = std::max(1u, tex.width >> level);
    const uint32_t mip_h = std::max(1u, tex.height >> level);
    w = std::min(w ? w : mip_w, mip_w);
    h = std::min(h ? h : mip_h, mip_h);
    if (w == 0 || h == 0) return 0;

    const uint32_t eff_fmt = d3d_fmt ? d3d_fmt : tex.d3d_fmt;
    const bool is_bc = (tex.is_native_bc != 0u) || is_bc_vk_format(tex.vk_fmt);
    if (is_bc) {
        if (w < mip_w && (w & 3u) != 0u) w = std::min(mip_w, (w + 3u) & ~3u);
        if (h < mip_h && (h & 3u) != 0u) h = std::min(mip_h, (h + 3u) & ~3u);
    }

    uint32_t dst_row_bytes = 0u;
    uint32_t dst_rows = 0u;
    const uint64_t total_bytes64 = vk_fmt_level_bytes(tex.vk_fmt, w, h, 1u, &dst_row_bytes, &dst_rows);
    if (total_bytes64 == 0ULL || total_bytes64 > DW8_VK_DMA_RING_BYTES) return 0;
    const uint32_t total_bytes = static_cast<uint32_t>(total_bytes64);
    if (b.dma_ring_cursor + total_bytes > DW8_VK_DMA_RING_BYTES) b.dma_ring_cursor = 0;
    const uint32_t off = b.dma_ring_cursor;

    stage_d3d9_slice_to_vk(b.dma_ring_ptr + off, dst_row_bytes, dst_rows, tex.vk_fmt,
                           static_cast<const uint8_t *>(pixels), src_pitch, w, h, eff_fmt);
    record_texture_mip_shadow(tex, level, face, w, h, 1u, b.dma_ring_ptr + off, total_bytes);
    if (level < 32u) {
        tex.face_uploaded_mip_mask[face] |= (1u << level);
        tex.uploaded_mip_mask |= (1u << level);
    }
    refresh_texture_view_mip_clamp(b, tex);
    b.dma_ring_cursor = (off + total_bytes + 255u) & ~255u;

    if (b.rendering_active) end_rendering_if_active(b);
    flush_enc_worker(b);
    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);

    VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    pre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    pre.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    pre.oldLayout = tex.layout;
    pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image = tex.image;
    pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 6};
    VkDependencyInfo di0{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di0.imageMemoryBarrierCount = 1; di0.pImageMemoryBarriers = &pre;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di0);

    VkBufferImageCopy bic{};
    bic.bufferOffset = off;
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
    bic.imageExtent = {w, h, 1};
    b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    VkImageMemoryBarrier2 rel{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    rel.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    rel.dstStageMask = b.has_dedicated_xfer_qf ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    rel.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rel.srcQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.xfer_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.dstQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.gfx_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.image = tex.image;
    rel.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 6};
    VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di1.imageMemoryBarrierCount = 1; di1.pImageMemoryBarriers = &rel;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di1);
    b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);

    uint64_t sv = ++b.dma_timeline_val;
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = b.xfer_cmd;
    VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    sig.semaphore = b.dma_timeline_sem; sig.value = sv; sig.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cbsi;
    si2.signalSemaphoreInfoCount = 1; si2.pSignalSemaphoreInfos = &sig;
    b.vk.pfn_vkQueueSubmit2(b.xfer_queue, 1, &si2, VK_NULL_HANDLE);
    VkSemaphoreWaitInfo swi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    swi.semaphoreCount = 1; swi.pSemaphores = &b.dma_timeline_sem; swi.pValues = &sv;
    b.vk.pfn_vkWaitSemaphores(b.device, &swi, kFenceTimeoutNs);

    if (b.has_dedicated_xfer_qf) {
        ensure_frame_cmd_begun(b);
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncImgBarrierPayload acq{};
            acq.frame_idx = b.cur_frame; acq.src_qf = b.xfer_qf; acq.dst_qf = b.gfx_qf;
            acq.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            acq.old_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            acq.new_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            acq.base_layer = 0u; acq.layer_count = 6u;
            acq.image_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex.image));
            acq.src_stage = VK_PIPELINE_STAGE_2_NONE; acq.src_access = 0u;
            acq.dst_stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            acq.dst_access = VK_ACCESS_2_SHADER_READ_BIT;
            enc_push_and_wake(b, ENC_OP_IMG_BARRIER, &acq, sizeof(acq));
        }
        b.pending_dma_wait_val = std::max(b.pending_dma_wait_val, sv);
    }
    tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return 1;
}

int dw8_vk_create_volume_texture(uint32_t tex_id, uint32_t w, uint32_t h, uint32_t depth,
                                 uint32_t levels, uint32_t usage, uint32_t d3d_fmt, uint32_t /*pool*/) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    if (auto prev = b.textures.find(tex_id); prev != b.textures.end()) {
        queue_deferred_destroy_tex(b, prev->second);
        prev->second = TextureObj{};
    }
    TextureObj &tex = b.textures[tex_id];
    tex.id = tex_id;
    const uint32_t req_w = w ? w : 1u;
    const uint32_t req_h = h ? h : 1u;
    const uint32_t req_d = depth ? depth : 1u;
    tex.guest_w = req_w;
    tex.guest_h = req_h;
    tex.orig_w = req_w;
    tex.orig_h = req_h;
    tex.d3d_fmt = d3d_fmt;
    tex.is_3d = 1;
    tex.depth = req_d;

    int is_depth = 0;
    VkFormat vk_fmt = d3d_to_vk_format_dim(d3d_fmt, &is_depth, true);
    tex.is_depth = is_depth;
    tex.is_rt = (usage & 1u) ? 1 : 0;
    tex.is_native_bc = 0u;
    if (!is_depth && !tex.is_rt) {
        const uint32_t full_mips = calc_full_mip_count_3d(req_w, req_h, req_d);
        tex.levels = (levels == 0u) ? full_mips : std::min(levels, full_mips);
    } else {
        tex.levels = 1u;
    }

    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageAspectFlags asp = VK_IMAGE_ASPECT_COLOR_BIT;
    allocate_image_with_tile_fallback(tex, 0u, u, req_w, req_h, vk_fmt, asp,
                                      req_d, 1u, VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D);
    return (tex.image != VK_NULL_HANDLE) ? 1 : 0;
}

int dw8_vk_upload_volume_box(uint32_t tex_id, uint32_t level, const void *pixels,
                             uint32_t row_pitch, uint32_t slice_pitch,
                             uint32_t w, uint32_t h, uint32_t depth, uint32_t d3d_fmt) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || !pixels || !b.dma_ring_ptr) return 0;

    auto it = b.textures.find(tex_id);
    if (it == b.textures.end() || it->second.image == VK_NULL_HANDLE || !it->second.is_3d) return 0;
    TextureObj &tex = it->second;
    if (level >= tex.levels) return 1;

    const uint32_t mip_w = std::max(1u, tex.width >> level);
    const uint32_t mip_h = std::max(1u, tex.height >> level);
    const uint32_t mip_d = std::max(1u, tex.depth >> level);
    w = std::min(w ? w : mip_w, mip_w);
    h = std::min(h ? h : mip_h, mip_h);
    depth = std::min(depth ? depth : mip_d, mip_d);
    if (w == 0 || h == 0 || depth == 0) return 0;

    const uint32_t eff_fmt = d3d_fmt ? d3d_fmt : tex.d3d_fmt;
    uint32_t dst_row = 0u;
    uint32_t dst_rows = 0u;
    const uint64_t total64 = vk_fmt_level_bytes(tex.vk_fmt, w, h, depth, &dst_row, &dst_rows);
    if (total64 == 0ULL || total64 > DW8_VK_DMA_RING_BYTES) return 0;
    const uint32_t dst_slice = dst_row * dst_rows;
    const uint32_t total_bytes = static_cast<uint32_t>(total64);
    if (b.dma_ring_cursor + total_bytes > DW8_VK_DMA_RING_BYTES) b.dma_ring_cursor = 0;
    const uint32_t off = b.dma_ring_cursor;

    const uint32_t src_rp = row_pitch ? row_pitch : dw8_d3d9_fmt_row_pitch(eff_fmt, w);
    const uint64_t def_sp64 = dw8_d3d9_fmt_slice_pitch(eff_fmt, w, h);
    const uint32_t src_sp = slice_pitch ? slice_pitch : static_cast<uint32_t>(def_sp64);
    const uint8_t *src = static_cast<const uint8_t *>(pixels);
    for (uint32_t z = 0; z < depth; ++z) {
        stage_d3d9_slice_to_vk(b.dma_ring_ptr + off + static_cast<size_t>(z) * dst_slice,
                               dst_row, dst_rows, tex.vk_fmt,
                               src + static_cast<size_t>(z) * src_sp, src_rp, w, h, eff_fmt);
    }
    record_texture_mip_shadow(tex, level, 0u, w, h, depth, b.dma_ring_ptr + off, total_bytes);
    if (level < 32u) tex.uploaded_mip_mask |= (1u << level);
    refresh_texture_view_mip_clamp(b, tex);
    b.dma_ring_cursor = (off + total_bytes + 255u) & ~255u;

    if (b.rendering_active) end_rendering_if_active(b);
    flush_enc_worker(b);
    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);

    transition_image_barrier(b, b.xfer_cmd, tex.image, VK_IMAGE_ASPECT_COLOR_BIT, tex.layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkBufferImageCopy bic{};
    bic.bufferOffset = off;
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    bic.imageExtent = {w, h, depth};
    b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    VkImageMemoryBarrier2 rel{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    rel.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    rel.dstStageMask = b.has_dedicated_xfer_qf ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    rel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    rel.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rel.srcQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.xfer_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.dstQueueFamilyIndex = b.has_dedicated_xfer_qf ? b.gfx_qf : VK_QUEUE_FAMILY_IGNORED;
    rel.image = tex.image;
    rel.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di1.imageMemoryBarrierCount = 1; di1.pImageMemoryBarriers = &rel;
    b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di1);
    b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);

    uint64_t sv = ++b.dma_timeline_val;
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = b.xfer_cmd;
    VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    sig.semaphore = b.dma_timeline_sem; sig.value = sv; sig.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cbsi;
    si2.signalSemaphoreInfoCount = 1; si2.pSignalSemaphoreInfos = &sig;
    b.vk.pfn_vkQueueSubmit2(b.xfer_queue, 1, &si2, VK_NULL_HANDLE);
    VkSemaphoreWaitInfo swi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    swi.semaphoreCount = 1; swi.pSemaphores = &b.dma_timeline_sem; swi.pValues = &sv;
    b.vk.pfn_vkWaitSemaphores(b.device, &swi, kFenceTimeoutNs);

    if (b.has_dedicated_xfer_qf) {
        VkCommandBuffer gcmd = ensure_frame_cmd_begun(b);
        if (b.enc_running.load(std::memory_order_acquire)) {
            EncImgBarrierPayload acq{};
            acq.frame_idx = b.cur_frame; acq.src_qf = b.xfer_qf; acq.dst_qf = b.gfx_qf;
            acq.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            acq.old_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            acq.new_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            acq.base_layer = 0u; acq.layer_count = 1u;
            acq.image_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex.image));
            acq.src_stage = VK_PIPELINE_STAGE_2_NONE; acq.src_access = 0u;
            acq.dst_stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            acq.dst_access = VK_ACCESS_2_SHADER_READ_BIT;
            enc_push_and_wake(b, ENC_OP_IMG_BARRIER, &acq, sizeof(acq));
        } else {
            VkImageMemoryBarrier2 acq{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            acq.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            acq.srcAccessMask = 0;
            acq.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            acq.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            acq.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            acq.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            acq.srcQueueFamilyIndex = b.xfer_qf;
            acq.dstQueueFamilyIndex = b.gfx_qf;
            acq.image = tex.image;
            acq.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
            VkDependencyInfo di_acq{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di_acq.imageMemoryBarrierCount = 1;
            di_acq.pImageMemoryBarriers = &acq;
            b.vk.pfn_vkCmdPipelineBarrier2(gcmd, &di_acq);
        }
        b.pending_dma_wait_val = std::max(b.pending_dma_wait_val, sv);
    }
    tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return 1;
}

int dw8_vk_set_texture(uint32_t stage, uint32_t tex_id) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (stage == 256u) {
        b.bound_dmap_tex = tex_id;
        return 1;
    }
    int slot = map_d3d_sampler_stage(stage);
    if (slot >= 0) {
        b.bound_tex[slot] = tex_id;
        if (tex_id != 0u) {
            auto it = b.textures.find(tex_id);
            if (it != b.textures.end() && it->second.is_depth) {
                it->second.is_depth_sampled = 1u;
            }
        }
    }
    return 1;
}

int dw8_vk_create_render_target_surface(uint32_t surf_id, uint32_t w, uint32_t h,
                                        uint32_t d3d_fmt, int is_depth) {
    return dw8_vk_create_texture(surf_id, w, h, 1, is_depth ? 2u : 1u, d3d_fmt, 0);
}

int dw8_vk_release_resource(uint32_t res_id) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    FrameSync &fs = b.frames[b.cur_frame];
    for (uint32_t i = 0; i < kMaxRenderTargets; ++i) {
        if (b.bound_rt[i] == res_id) b.bound_rt[i] = 0;
    }
    if (b.bound_ds == res_id) b.bound_ds = 0;
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        if (b.bound_tex[s] == res_id) b.bound_tex[s] = 0;
    }
    if (b.bound_dmap_tex == res_id) b.bound_dmap_tex = 0;
    for (uint32_t st = 0; st < 16u; ++st) {
        if (b.bound_vb[st] == res_id) b.bound_vb[st] = 0;
    }
    if (b.bound_ib == res_id) b.bound_ib = 0;
    if (b.bound_vs == res_id) b.bound_vs = 0;
    if (b.bound_ps == res_id) b.bound_ps = 0;
    if (b.bound_vdecl == res_id) b.bound_vdecl = 0;

    if (auto it = b.textures.find(res_id); it != b.textures.end()) {
        queue_deferred_destroy_tex(b, it->second);
        b.textures.erase(it);
    }
    if (auto it = b.buffers.find(res_id); it != b.buffers.end()) {
        if (it->second.mapped && it->second.mem != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, it->second.mem);
            it->second.mapped = nullptr;
        }
        if (it->second.buf != VK_NULL_HANDLE) fs.deferred_buffers.push_back(it->second.buf);
        if (it->second.mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(it->second.mem);
        b.buffers.erase(it);
    }
    if (auto it = b.shaders.find(res_id); it != b.shaders.end()) {
        if (it->second.module != VK_NULL_HANDLE) fs.deferred_shaders.push_back(it->second.module);
        for (auto &tkv : it->second.trimmed_ps_modules) {
            if (tkv.second != VK_NULL_HANDLE) fs.deferred_shaders.push_back(tkv.second);
        }
        it->second.trimmed_ps_modules.clear();
        for (auto &skv : it->second.spec_ps_modules) {
            if (skv.second != VK_NULL_HANDLE) fs.deferred_shaders.push_back(skv.second);
        }
        it->second.spec_ps_modules.clear();
        b.shaders.erase(it);
    }
    b.vdecls.erase(res_id);
    return 1;
}

int dw8_vk_create_buffer(uint32_t buf_id, uint32_t size_bytes, uint32_t usage, int is_index) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    if (auto prev = b.buffers.find(buf_id); prev != b.buffers.end()) {
        FrameSync &fs = b.frames[b.cur_frame];
        if (prev->second.mapped && prev->second.mem != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, prev->second.mem);
            prev->second.mapped = nullptr;
        }
        if (prev->second.buf != VK_NULL_HANDLE) fs.deferred_buffers.push_back(prev->second.buf);
        if (prev->second.mem != VK_NULL_HANDLE) fs.deferred_mems.push_back(prev->second.mem);
        prev->second = BufferObj{};
    }
    BufferObj &bo = b.buffers[buf_id];
    bo.id = buf_id;
    bo.size = std::max<uint32_t>(size_bytes, 64u);
    bo.usage = usage;
    bo.is_index = is_index;
    bo.shadow.resize(bo.size, 0);

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bo.size;
    bci.usage = is_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &bo.buf) != VK_SUCCESS) return 0;

    VkMemoryRequirements mr{};
    b.vk.pfn_vkGetBufferMemoryRequirements(b.device, bo.buf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_memory_type_exact(
        mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
    b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &bo.mem);
    b.vk.pfn_vkBindBufferMemory(b.device, bo.buf, bo.mem, 0);
    b.vk.pfn_vkMapMemory(b.device, bo.mem, 0, bo.size, 0, &bo.mapped);
    bo.live_buf = bo.buf;
    bo.live_base_off = 0u;
    bo.live_ptr = static_cast<uint8_t *>(bo.mapped);
    bo.live_frame_id = UINT64_MAX;
    bo.last_drawn_frame = UINT64_MAX;
    bo.persistent_dirty = false;
    return 1;
}

int dw8_vk_upload_buffer(uint32_t buf_id, uint32_t offset, uint32_t size_bytes,
                         const void *data, uint32_t lock_flags) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    auto it = b.buffers.find(buf_id);
    if (it == b.buffers.end() || !data || size_bytes == 0) return 0;
    BufferObj &bo = it->second;
    if (offset >= bo.size) return 0;
    if (offset + size_bytes > bo.size) size_bytes = bo.size - offset;
    if (size_bytes == 0) return 0;

    if (bo.shadow.size() < bo.size) bo.shadow.resize(bo.size, 0);
    std::memcpy(bo.shadow.data() + offset, data, size_bytes);

    const uint64_t fid = b.monotonic_frame_counter;
    const bool is_nooverwrite = (lock_flags & 0x1000u) != 0u; /* D3DLOCK_NOOVERWRITE */
    const bool is_discard     = (lock_flags & 0x2000u) != 0u; /* D3DLOCK_DISCARD */
    const bool persistent_in_flight =
        (bo.last_drawn_frame != UINT64_MAX) &&
        (fid < bo.last_drawn_frame + DW8_VK_MAX_FRAMES_IN_FLIGHT);

    /* If this buffer was already referenced by a draw earlier in the current frame or is still
     * in flight on an earlier frame's GPU command buffer, version into the per-frame transient
     * geometry ring on DISCARD or non-NOOVERWRITE so in-flight GPU draws see immutable data. */
    if ((bo.last_drawn_frame == fid || persistent_in_flight) && (is_discard || !is_nooverwrite)) {
        VkBuffer sbuf = VK_NULL_HANDLE;
        uint32_t soff = 0u;
        uint8_t *sptr = nullptr;
        if (alloc_frame_geom_slice(b, bo.size, sbuf, soff, sptr)) {
            std::memcpy(sptr, bo.shadow.data(), bo.size);
            bo.live_buf = sbuf;
            bo.live_base_off = soff;
            bo.live_ptr = sptr;
            bo.live_frame_id = fid;
            bo.persistent_dirty = true;
            return 1;
        }
    }

    if (bo.live_frame_id == fid && bo.live_buf != VK_NULL_HANDLE && bo.live_buf != bo.buf && bo.live_ptr) {
        std::memcpy(bo.live_ptr + offset, data, size_bytes);
        bo.persistent_dirty = true;
        return 1;
    }

    /* If persistent_dirty from a previous frame's transient slice and bo.buf may still be in flight,
     * promote to a fresh transient slice for this frame rather than clobbering bo.mapped early. */
    if (bo.persistent_dirty && persistent_in_flight) {
        VkBuffer sbuf = VK_NULL_HANDLE;
        uint32_t soff = 0u;
        uint8_t *sptr = nullptr;
        if (alloc_frame_geom_slice(b, bo.size, sbuf, soff, sptr)) {
            std::memcpy(sptr, bo.shadow.data(), bo.size);
            bo.live_buf = sbuf;
            bo.live_base_off = soff;
            bo.live_ptr = sptr;
            bo.live_frame_id = fid;
            return 1;
        }
    }

    /* Reset back to persistent VkBuffer when safe (previous frame's fence waited) */
    bo.live_buf = bo.buf;
    bo.live_base_off = 0u;
    bo.live_ptr = static_cast<uint8_t *>(bo.mapped);
    bo.live_frame_id = fid;
    if (bo.mapped) {
        if (bo.persistent_dirty) {
            std::memcpy(bo.mapped, bo.shadow.data(), bo.size);
            bo.persistent_dirty = false;
        } else {
            std::memcpy(static_cast<uint8_t *>(bo.mapped) + offset, data, size_bytes);
        }
    }
    return 1;
}

int dw8_vk_create_vertex_decl(uint32_t decl_id, const void *d3d_elems, uint32_t num_elems) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    VertexDeclObj &vd = b.vdecls[decl_id];
    vd.id = decl_id;
    vd.attrs.clear();
    vd.raw_elems.clear();

    struct D3DVertElem {
        uint16_t stream;
        uint16_t offset;
        uint8_t type;
        uint8_t method;
        uint8_t usage;
        uint8_t usage_idx;
    };
    const auto *elems = static_cast<const D3DVertElem *>(d3d_elems);
    for (uint32_t i = 0; elems && i < num_elems; ++i) {
        if (elems[i].stream == 0xFF) break;
        vd.raw_elems.push_back({elems[i].stream, elems[i].offset, elems[i].type,
                                elems[i].method, elems[i].usage, elems[i].usage_idx});
        uint32_t loc = elems[i].usage_idx;
        if (elems[i].usage == 3) loc = 1;       /* NORMAL */
        else if (elems[i].usage == 10) loc = 2; /* COLOR */
        else if (elems[i].usage == 5) loc = 4u + elems[i].usage_idx; /* TEXCOORD */
        vd.attrs.push_back({loc, elems[i].stream, elems[i].offset, decl_type_to_vk_format(elems[i].type), 0u});
    }
    vd.hash32 = static_cast<uint32_t>(fnv1a_bytes(vd.raw_elems.data(), vd.raw_elems.size() * sizeof(RawVertexElem)));
    return 1;
}

int dw8_vk_set_vertex_decl(uint32_t decl_id) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    b.bound_vdecl = decl_id;
    if (decl_id != 0u) b.bound_fvf = 0u;
    return 1;
}

int dw8_vk_set_fvf(uint32_t fvf) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    b.bound_fvf = fvf;
    if (fvf != 0u) b.bound_vdecl = 0u;
    return 1;
}

int dw8_vk_set_stream_source(uint32_t stream, uint32_t vb_id, uint32_t offset_bytes, uint32_t stride) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (stream < 16u) {
        b.bound_vb[stream] = vb_id;
        b.bound_vb_off[stream] = offset_bytes;
        b.bound_vb_stride[stream] = stride;
    }
    return 1;
}

int dw8_vk_set_stream_source_freq(uint32_t stream, uint32_t freq) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (stream < 16u) {
        g_vk_stream_freq[stream] = freq;
    }
    return 1;
}

void dw8_vk_reset_stream_source_freq(void) {
    using namespace dw8::vk;
    for (uint32_t i = 0; i < 16u; ++i) {
        g_vk_stream_freq[i] = 1u;
    }
}

int dw8_vk_set_indices(uint32_t ib_id) {
    dw8::vk::backend().bound_ib = ib_id;
    return 1;
}

int dw8_vk_create_shader(uint32_t shader_id, const uint32_t *bytecode, uint32_t max_dwords, int is_ps) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || !bytecode || max_dwords == 0) return 0;

    uint64_t h = dw8::sm3::hash_sm3_bytecode(bytecode, max_dwords);
    if (auto prev = b.shaders.find(shader_id); prev != b.shaders.end()) {
        if (prev->second.module != VK_NULL_HANDLE) {
            b.frames[b.cur_frame].deferred_shaders.push_back(prev->second.module);
        }
        for (auto &tkv : prev->second.trimmed_ps_modules) {
            if (tkv.second != VK_NULL_HANDLE) {
                b.frames[b.cur_frame].deferred_shaders.push_back(tkv.second);
            }
        }
        prev->second.trimmed_ps_modules.clear();
        for (auto &skv : prev->second.spec_ps_modules) {
            if (skv.second != VK_NULL_HANDLE) {
                b.frames[b.cur_frame].deferred_shaders.push_back(skv.second);
            }
        }
        prev->second.spec_ps_modules.clear();
        prev->second = ShaderObj{};
    }
    ShaderObj &so = b.shaders[shader_id];
    so.id = shader_id;
    so.is_ps = is_ps;
    so.hash64 = h;
    so.bytecode.assign(bytecode, bytecode + max_dwords);

    const bool strict_spv_opts = spv_strict_options_enabled();
    uint32_t opt_hash32 = 0u;
    dw8_vk_spv_options_t opts = make_runtime_spv_options(&opt_hash32);

    CachedSpvEntry *pw = find_prewarm_spv_entry(b, h, opt_hash32, strict_spv_opts);
    if (pw != nullptr && !pw->spv.empty()) {
        so.base_spv_words = pw->spv;
        so.spv_words = pw->spv;
        so.ubo_vec4_count = pw->ubo_vec4_count;
        so.sampler_mask = pw->sampler_mask;
        so.input_mask = pw->input_mask;
        so.output_mask = pw->output_mask;
        so.vs_out_loc_mask = pw->vs_out_loc_mask;
        so.ps_in_loc_mask = pw->ps_in_loc_mask;
    } else {
        b.spv_jit_fallbacks++;
        dw8_vk_shader_info_t info{};
        char err[256] = {};
        if (dw8_vk_translate_sm3_to_spv(bytecode, max_dwords, is_ps, &opts, &info, err, sizeof(err)) == 0) {
            so.hash64 = info.bytecode_hash64;
            so.has_texkill = info.has_texkill;
            so.ubo_vec4_count = info.ubo_vec4_count;
            so.sampler_mask = info.sampler_mask;
            so.input_mask = info.input_mask;
            so.output_mask = info.output_mask;
            so.vs_out_loc_mask = info.vs_out_loc_mask;
            so.ps_in_loc_mask = info.ps_in_loc_mask;
            so.base_spv_words.assign(info.spv_words, info.spv_words + info.spv_word_count);
            so.spv_words = so.base_spv_words;
            {
                CachedSpvEntry ce;
                ce.bytecode_hash64 = info.bytecode_hash64;
                ce.options_hash32 = opt_hash32;
                ce.is_ps = static_cast<uint32_t>(is_ps ? 1 : 0);
                ce.input_mask = info.input_mask;
                ce.output_mask = info.output_mask;
                ce.sampler_mask = info.sampler_mask;
                ce.cube_sampler_mask = info.cube_sampler_mask;
                ce.vol_sampler_mask = info.vol_sampler_mask;
                ce.ubo_vec4_count = info.ubo_vec4_count;
                ce.vs_out_loc_mask = info.vs_out_loc_mask;
                ce.ps_in_loc_mask = info.ps_in_loc_mask;
                ce.flags = (info.writes_depth ? 1u : 0u) |
                           (info.emitted_depth_out ? 2u : 0u) |
                           (info.uses_vpos ? 4u : 0u) |
                           (info.uses_psize ? 8u : 0u);
                ce.spv = so.base_spv_words;
                b.prewarm_spv[SpvCacheKey{ce.bytecode_hash64, ce.options_hash32}] = std::move(ce);
            }
            dw8_vk_free_shader_info(&info);
        }
    }

    if (is_ps && !so.base_spv_words.empty()) {
        auto parsed = std::make_shared<respv::Shader>();
        if (parsed->parse(so.base_spv_words.data(), so.base_spv_words.size() * sizeof(uint32_t), false)) {
            so.parsed_respv = parsed;
            std::vector<uint32_t> opaque_spv;
            if (specialize_respv_ps_words(*parsed, DW8_VK_ALPHA_DISABLED, 0u, opaque_spv) &&
                !opaque_spv.empty()) {
                so.spv_words = std::move(opaque_spv);
            }
        }
    }

    if (!is_ps) {
        dw8::sm3::ParsedShader parsed{};
        std::string perr;
        if (dw8::sm3::parse_bytecode(bytecode, max_dwords, 0, parsed, perr)) {
            for (uint32_t i = 0; i < 16u; ++i) {
                so.vs_in_decls[i].declared = parsed.in_decls[i].declared ? 1u : 0u;
                so.vs_in_decls[i].usage = static_cast<uint8_t>(parsed.in_decls[i].usage);
                so.vs_in_decls[i].uindex = static_cast<uint8_t>(parsed.in_decls[i].uindex);
            }
            if (so.input_mask == 0u) so.input_mask = parsed.input_mask;
            if (so.vs_out_loc_mask == 0u) {
                for (uint32_t oi = 0; oi < 16u; ++oi) {
                    if (!parsed.out_decls[oi].declared) continue;
                    if (parsed.out_decls[oi].usage == 10u /* COLOR */ && parsed.out_decls[oi].uindex == 0u) {
                        so.vs_out_loc_mask |= 1u;
                    } else if (parsed.out_decls[oi].usage == 5u /* TEXCOORD */ && parsed.out_decls[oi].uindex == 0u) {
                        so.vs_out_loc_mask |= 4u;
                    }
                }
            }
        }
    }

    if (!so.spv_words.empty()) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = so.spv_words.size() * sizeof(uint32_t);
        smci.pCode = so.spv_words.data();
        b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &so.module);
    }
    return 1;
}

int dw8_vk_set_shader(uint32_t shader_id, int is_ps) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (is_ps) b.bound_ps = shader_id;
    else b.bound_vs = shader_id;
    return 1;
}

int dw8_vk_set_shader_const_f(int is_ps, uint32_t start, const float *data, uint32_t count) {
    if (is_ps) dw8::vk::rhi_cbs().const_set_ps_f(start, data, count);
    else dw8::vk::rhi_cbs().const_set_vs_f(start, data, count);
    return 1;
}

int dw8_vk_set_shader_const_i(int is_ps, uint32_t start, const int32_t *data, uint32_t count) {
    if (is_ps) dw8::vk::rhi_cbs().const_set_ps_i(start, data, count);
    else dw8::vk::rhi_cbs().const_set_vs_i(start, data, count);
    return 1;
}

int dw8_vk_set_shader_const_b(int is_ps, uint32_t start, const int32_t *data, uint32_t count) {
    if (is_ps) dw8::vk::rhi_cbs().const_set_ps_b(start, data, count);
    else dw8::vk::rhi_cbs().const_set_vs_b(start, data, count);
    return 1;
}

static void record_draw_breadcrumb(dw8::vk::AdrenoBackend &b) {
    uint32_t vs_h32 = 1u;
    uint32_t ps_h32 = 2u;
    if (b.bound_vs != 0u) {
        auto it = b.shaders.find(b.bound_vs);
        if (it != b.shaders.end()) vs_h32 = static_cast<uint32_t>(it->second.hash64 & 0xFFFFFFFFu);
    }
    if (b.bound_ps != 0u) {
        auto it = b.shaders.find(b.bound_ps);
        if (it != b.shaders.end()) ps_h32 = static_cast<uint32_t>(it->second.hash64 & 0xFFFFFFFFu);
    }
    b.active_pass_last_vs_h32 = vs_h32;
    b.active_pass_last_ps_h32 = ps_h32;
    b.active_pass_draw_count++;
    b.frame_draw_count++;
    if (bisect_is_target_frame(b)) {
        bisect_on_draw(b, b.bound_vs, b.bound_ps, vs_h32, ps_h32);
    }
    if (b.breadcrumb_mode >= 2) {
        const uint32_t head = b.cpu_draw_ring_head.fetch_add(1u, std::memory_order_relaxed);
        const uint32_t seq  = b.cpu_draw_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        dw8::vk::VkCpuDrawRingEntry &e = b.cpu_draw_ring[head & (dw8::vk::kVkCpuDrawRingCap - 1u)];
        e.draw_idx = seq;
        e.vs_hash32 = vs_h32;
        e.ps_hash32 = ps_h32;
        e.frame = b.monotonic_frame_counter;
    }
}

static void sync_and_bind_draw_buffers(dw8::vk::AdrenoBackend &b, dw8::vk::EncDrawPayload &pkt, int is_indexed) {
    using namespace dw8::vk;
    const uint64_t fid = b.monotonic_frame_counter;
    pkt.vb_mask = 0u;
    for (uint32_t st = 0; st < 4u; ++st) {
        if (b.bound_vb[st] != 0) {
            auto it = b.buffers.find(b.bound_vb[st]);
            if (it != b.buffers.end() && it->second.buf != VK_NULL_HANDLE) {
                BufferObj &bo = it->second;
                if (bo.live_frame_id != fid || bo.live_buf == VK_NULL_HANDLE) {
                    const bool in_fl = (bo.last_drawn_frame != UINT64_MAX) &&
                                       (fid < bo.last_drawn_frame + DW8_VK_MAX_FRAMES_IN_FLIGHT);
                    if (bo.persistent_dirty && in_fl && !bo.shadow.empty()) {
                        VkBuffer sbuf = VK_NULL_HANDLE;
                        uint32_t soff = 0u;
                        uint8_t *sptr = nullptr;
                        if (alloc_frame_geom_slice(b, bo.size, sbuf, soff, sptr)) {
                            std::memcpy(sptr, bo.shadow.data(), bo.size);
                            bo.live_buf = sbuf;
                            bo.live_base_off = soff;
                            bo.live_ptr = sptr;
                            bo.live_frame_id = fid;
                        }
                    }
                    if (bo.live_frame_id != fid || bo.live_buf == VK_NULL_HANDLE) {
                        bo.live_buf = bo.buf;
                        bo.live_base_off = 0u;
                        bo.live_ptr = static_cast<uint8_t *>(bo.mapped);
                        bo.live_frame_id = fid;
                        if (bo.persistent_dirty && bo.mapped && !bo.shadow.empty()) {
                            std::memcpy(bo.mapped, bo.shadow.data(), bo.size);
                            bo.persistent_dirty = false;
                        }
                    }
                }
                bo.last_drawn_frame = fid;
                pkt.vb_u64[st] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bo.live_buf));
                pkt.vb_off[st] = static_cast<uint64_t>(bo.live_base_off) + static_cast<uint64_t>(b.bound_vb_off[st]);
                if (pkt.vb_off[st] >= static_cast<uint64_t>(bo.size + bo.live_base_off)) {
                    pkt.vb_off[st] = static_cast<uint64_t>(bo.live_base_off);
                }
                pkt.vb_mask |= (1u << st);
            }
        }
        /* Always bind dummy buffer on unbound streams 0..3 if caller didn't bind one (satisfies VUID-vkCmdDraw-None-02721) */
        if (((pkt.vb_mask >> st) & 1u) == 0u && b.dummy_attr_buf != VK_NULL_HANDLE) {
            pkt.vb_u64[st] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.dummy_attr_buf));
            pkt.vb_off[st] = 0u;
            pkt.vb_mask |= (1u << st);
        }
    }
    if (is_indexed && b.bound_ib != 0) {
        auto it = b.buffers.find(b.bound_ib);
        if (it != b.buffers.end() && it->second.buf != VK_NULL_HANDLE) {
            BufferObj &bo = it->second;
            if (bo.live_frame_id != fid || bo.live_buf == VK_NULL_HANDLE) {
                const bool in_fl = (bo.last_drawn_frame != UINT64_MAX) &&
                                   (fid < bo.last_drawn_frame + DW8_VK_MAX_FRAMES_IN_FLIGHT);
                if (bo.persistent_dirty && in_fl && !bo.shadow.empty()) {
                    VkBuffer sbuf = VK_NULL_HANDLE;
                    uint32_t soff = 0u;
                    uint8_t *sptr = nullptr;
                    if (alloc_frame_geom_slice(b, bo.size, sbuf, soff, sptr)) {
                        std::memcpy(sptr, bo.shadow.data(), bo.size);
                        bo.live_buf = sbuf;
                        bo.live_base_off = soff;
                        bo.live_ptr = sptr;
                        bo.live_frame_id = fid;
                    }
                }
                if (bo.live_frame_id != fid || bo.live_buf == VK_NULL_HANDLE) {
                    bo.live_buf = bo.buf;
                    bo.live_base_off = 0u;
                    bo.live_ptr = static_cast<uint8_t *>(bo.mapped);
                    bo.live_frame_id = fid;
                    if (bo.persistent_dirty && bo.mapped && !bo.shadow.empty()) {
                        std::memcpy(bo.mapped, bo.shadow.data(), bo.size);
                        bo.persistent_dirty = false;
                    }
                }
            }
            bo.last_drawn_frame = fid;
            pkt.ib_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bo.live_buf));
            pkt.ib_off = static_cast<uint64_t>(bo.live_base_off);
            pkt.itype = (bo.is_index == 2) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        }
    }
}

int dw8_vk_draw_primitive(uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || prim_count == 0) return 0;

    TextureObj *prev_rt = active_color_target(b);
    rhi_cbs().notify_draw(is_rhw_decl_active(b), prim_count);
    TextureObj *next_rt = active_color_target(b);
    const int want_srgb = (next_rt != nullptr && b.render_states[194] != 0u && next_rt->view_srgb != VK_NULL_HANDLE) ? 1 : 0;
    if (b.rendering_active && (next_rt != prev_rt || want_srgb != b.cur_render_srgb)) end_rendering_if_active(b);
    ensure_sampled_textures_readable(b);
    ensure_rendering_started(b);

    VkBuffer vs_buf = VK_NULL_HANDLE, ps_buf = VK_NULL_HANDLE;
    uint32_t vs_off = 0, ps_off = 0, ffp_vs_flags = 0;
    flush_dirty_constants_to_ubo(b, vs_buf, vs_off, ps_buf, ps_off);
    VkPipeline pipe = get_or_build_pso_ex(b, prim_type, rhi_cbs().consume_dof_pass_flag(), 0, 0, &ffp_vs_flags);
    if (pipe == VK_NULL_HANDLE) return 0;

    EncDrawPayload pkt{};
    prepare_draw_packet(b, pipe, vs_buf, vs_off, ps_buf, ps_off, ffp_vs_flags, pkt);
    sync_and_bind_draw_buffers(b, pkt, 0);
    pkt.vcnt = d3d_prim_vertex_count(prim_type, prim_count);
    pkt.first_v = start_vertex;
    pkt.is_indexed = 0u;
    record_draw_breadcrumb(b);
    enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));
    if (b.render_states[7] && b.render_states[14]) {
        if (TextureObj *ds = active_depth_target(b)) ds->depth_copy_dirty = 1;
    }
    return 1;
}

int dw8_vk_draw_indexed_primitive(uint32_t prim_type, int32_t base_vertex_idx,
                                  uint32_t /*min_vertex_idx*/, uint32_t /*num_vertices*/,
                                  uint32_t start_idx, uint32_t prim_count) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || prim_count == 0) return 0;

    TextureObj *prev_rt = active_color_target(b);
    rhi_cbs().notify_draw(is_rhw_decl_active(b), prim_count);
    TextureObj *next_rt = active_color_target(b);
    const int want_srgb = (next_rt != nullptr && b.render_states[194] != 0u && next_rt->view_srgb != VK_NULL_HANDLE) ? 1 : 0;
    if (b.rendering_active && (next_rt != prev_rt || want_srgb != b.cur_render_srgb)) end_rendering_if_active(b);
    ensure_sampled_textures_readable(b);
    ensure_rendering_started(b);

    VkBuffer vs_buf = VK_NULL_HANDLE, ps_buf = VK_NULL_HANDLE;
    uint32_t vs_off = 0, ps_off = 0, ffp_vs_flags = 0;
    flush_dirty_constants_to_ubo(b, vs_buf, vs_off, ps_buf, ps_off);
    VkPipeline pipe = get_or_build_pso_ex(b, prim_type, rhi_cbs().consume_dof_pass_flag(), 0, 0, &ffp_vs_flags);
    if (pipe == VK_NULL_HANDLE) return 0;

    uint32_t inst_cnt = 1u;
    if ((g_vk_stream_freq[0] & 0x40000000u) != 0u) {
        inst_cnt = g_vk_stream_freq[0] & 0x3FFFFFFFu;
        if (inst_cnt == 0u) return 1;
    }

    EncDrawPayload pkt{};
    prepare_draw_packet(b, pipe, vs_buf, vs_off, ps_buf, ps_off, ffp_vs_flags, pkt);
    sync_and_bind_draw_buffers(b, pkt, 1);
    pkt._vb_pad = inst_cnt;
    pkt.vcnt = d3d_prim_vertex_count(prim_type, prim_count);
    pkt.first_i = start_idx;
    pkt.base_v = base_vertex_idx;
    pkt.is_indexed = 1u;
    record_draw_breadcrumb(b);
    enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));
    if (b.render_states[7] && b.render_states[14]) {
        if (TextureObj *ds = active_depth_target(b)) ds->depth_copy_dirty = 1;
    }
    return 1;
}

int dw8_vk_draw_primitive_up(uint32_t prim_type, uint32_t prim_count,
                             const void *vertex_data, uint32_t stride) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || prim_count == 0) return 0;

    TextureObj *prev_rt = active_color_target(b);
    rhi_cbs().notify_draw(is_rhw_decl_active(b), prim_count);
    TextureObj *next_rt = active_color_target(b);
    const int want_srgb = (next_rt != nullptr && b.render_states[194] != 0u && next_rt->view_srgb != VK_NULL_HANDLE) ? 1 : 0;
    if (b.rendering_active && (next_rt != prev_rt || want_srgb != b.cur_render_srgb)) end_rendering_if_active(b);
    ensure_sampled_textures_readable(b);
    ensure_rendering_started(b);

    uint32_t vcnt = d3d_prim_vertex_count(prim_type, prim_count);
    VkBuffer vs_buf = VK_NULL_HANDLE, ps_buf = VK_NULL_HANDLE;
    uint32_t vs_off = 0, ps_off = 0, ffp_vs_flags = 0;
    flush_dirty_constants_to_ubo(b, vs_buf, vs_off, ps_buf, ps_off);
    VkPipeline pipe = get_or_build_pso_ex(b, prim_type, rhi_cbs().consume_dof_pass_flag(), 1, stride, &ffp_vs_flags);
    if (pipe == VK_NULL_HANDLE) return 0;

    EncDrawPayload pkt{};
    prepare_draw_packet(b, pipe, vs_buf, vs_off, ps_buf, ps_off, ffp_vs_flags, pkt);
    pkt.vb_mask = 0u;
    if (vertex_data && stride > 0) {
        VkBuffer gbuf = VK_NULL_HANDLE;
        uint32_t goff = 0;
        uint8_t *gptr = nullptr;
        if (alloc_frame_geom_slice(b, vcnt * stride, gbuf, goff, gptr)) {
            std::memcpy(gptr, vertex_data, vcnt * stride);
            pkt.vb_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gbuf));
            pkt.vb_off[0] = goff;
            pkt.vb_mask |= 1u;
        }
    }
    pkt.vcnt = vcnt;
    pkt.first_v = 0u;
    pkt.is_indexed = 0u;
    record_draw_breadcrumb(b);
    enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));
    if (b.render_states[7] && b.render_states[14]) {
        if (TextureObj *ds = active_depth_target(b)) ds->depth_copy_dirty = 1;
    }
    b.bound_vb[0] = 0;
    b.bound_vb_off[0] = 0;
    b.bound_vb_stride[0] = 0;
    return 1;
}

int dw8_vk_draw_indexed_primitive_up(uint32_t prim_type, uint32_t min_vertex_idx,
                                     uint32_t num_vertices, uint32_t prim_count,
                                     const void *index_data, uint32_t idx_fmt,
                                     const void *vertex_data, uint32_t stride) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || prim_count == 0) return 0;

    TextureObj *prev_rt = active_color_target(b);
    rhi_cbs().notify_draw(is_rhw_decl_active(b), prim_count);
    TextureObj *next_rt = active_color_target(b);
    const int want_srgb = (next_rt != nullptr && b.render_states[194] != 0u && next_rt->view_srgb != VK_NULL_HANDLE) ? 1 : 0;
    if (b.rendering_active && (next_rt != prev_rt || want_srgb != b.cur_render_srgb)) end_rendering_if_active(b);
    ensure_sampled_textures_readable(b);
    ensure_rendering_started(b);

    uint32_t icnt = d3d_prim_vertex_count(prim_type, prim_count);
    VkBuffer vs_buf = VK_NULL_HANDLE, ps_buf = VK_NULL_HANDLE;
    uint32_t vs_off = 0, ps_off = 0, ffp_vs_flags = 0;
    flush_dirty_constants_to_ubo(b, vs_buf, vs_off, ps_buf, ps_off);
    VkPipeline pipe = get_or_build_pso_ex(b, prim_type, rhi_cbs().consume_dof_pass_flag(), 1, stride, &ffp_vs_flags);
    if (pipe == VK_NULL_HANDLE) return 0;

    EncDrawPayload pkt{};
    prepare_draw_packet(b, pipe, vs_buf, vs_off, ps_buf, ps_off, ffp_vs_flags, pkt);
    pkt.vb_mask = 0u;
    const uint32_t total_verts = min_vertex_idx + num_vertices;
    if (vertex_data && stride > 0 && total_verts > 0) {
        VkBuffer vbuf = VK_NULL_HANDLE;
        uint32_t voff = 0;
        uint8_t *vptr = nullptr;
        if (alloc_frame_geom_slice(b, total_verts * stride, vbuf, voff, vptr)) {
            std::memcpy(vptr, vertex_data, total_verts * stride);
            pkt.vb_u64[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vbuf));
            pkt.vb_off[0] = voff;
            pkt.vb_mask |= 1u;
        }
    }
    if (index_data && icnt > 0) {
        uint32_t isz = (idx_fmt == 102u) ? 4u : 2u;
        VkBuffer ibuf = VK_NULL_HANDLE;
        uint32_t ioff = 0;
        uint8_t *iptr = nullptr;
        if (alloc_frame_geom_slice(b, icnt * isz, ibuf, ioff, iptr)) {
            std::memcpy(iptr, index_data, icnt * isz);
            pkt.ib_u64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ibuf));
            pkt.ib_off = ioff;
            pkt.itype = (isz == 4u) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        }
    }
    pkt.vcnt = icnt;
    pkt.first_i = 0u;
    pkt.base_v = 0;
    pkt.is_indexed = 1u;
    record_draw_breadcrumb(b);
    enc_push_and_wake(b, ENC_OP_DRAW, &pkt, sizeof(pkt));
    if (b.render_states[7] && b.render_states[14]) {
        if (TextureObj *ds = active_depth_target(b)) ds->depth_copy_dirty = 1;
    }
    b.bound_vb[0] = 0;
    b.bound_vb_off[0] = 0;
    b.bound_vb_stride[0] = 0;
    b.bound_ib = 0;
    return 1;
}

int dw8_vk_spatial_cr_cas_upscale_rgba8(const uint8_t *src_rgba, uint32_t src_w, uint32_t src_h,
                                        uint8_t *dst_rgba, uint32_t dst_w, uint32_t dst_h,
                                        float sharpness, int upscale_enable) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE || !src_rgba || !dst_rgba ||
        src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) {
        return 0;
    }
    if (b.builtin_vs_quad == VK_NULL_HANDLE || b.builtin_ps_spatial_cr_cas == VK_NULL_HANDLE) {
        return 0;
    }

    VkPipeline pipe = get_or_build_spatial_cr_cas_pso(b);
    if (pipe == VK_NULL_HANDLE) return 0;

    end_rendering_if_active(b);
    flush_enc_worker(b);
    if (b.recording_frame) {
        b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
        b.recording_frame = 0;
    }
    b.vk.pfn_vkDeviceWaitIdle(b.device);

    const size_t src_px = static_cast<size_t>(src_w) * static_cast<size_t>(src_h);
    const size_t dst_px = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
    const uint32_t src_bytes = static_cast<uint32_t>(src_px * 4u);
    const uint32_t dst_bytes = static_cast<uint32_t>(dst_px * 4u);

    auto create_host_buf = [&](uint32_t sz, VkBufferUsageFlags usage,
                               bool prefer_cached, VkBuffer &out_b, VkDeviceMemory &out_m) -> bool {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sz;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &out_b) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetBufferMemoryRequirements(b.device, out_b, &mr);
        const VkMemoryPropertyFlags want =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            (prefer_cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0u);
        uint32_t mt = UINT32_MAX;
        for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
            if (((mr.memoryTypeBits >> i) & 1u) && (b.mem_props.memoryTypes[i].propertyFlags & want) == want) {
                mt = i;
                break;
            }
        }
        if (mt == UINT32_MAX) {
            mt = find_memory_type_exact(mr.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                        b.mem_type_wc);
        }
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &out_m) != VK_SUCCESS) {
            b.vk.pfn_vkDestroyBuffer(b.device, out_b, nullptr);
            out_b = VK_NULL_HANDLE;
            return false;
        }
        b.vk.pfn_vkBindBufferMemory(b.device, out_b, out_m, 0);
        return true;
    };

    VkBuffer src_buf = VK_NULL_HANDLE, dst_buf = VK_NULL_HANDLE;
    VkDeviceMemory src_mem = VK_NULL_HANDLE, dst_mem = VK_NULL_HANDLE;
    TextureObj src_tex{}, dst_tex{};
    bool ok = false;

    auto cleanup = [&]() {
        destroy_texture_obj(b, src_tex);
        destroy_texture_obj(b, dst_tex);
        if (src_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, src_buf, nullptr);
        if (src_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, src_mem, nullptr);
        if (dst_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, dst_buf, nullptr);
        if (dst_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, dst_mem, nullptr);
    };

    if (!create_host_buf(src_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, src_buf, src_mem) ||
        !create_host_buf(dst_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, dst_buf, dst_mem)) {
        cleanup();
        return 0;
    }

    {
        uint8_t *sp = nullptr;
        if (b.vk.pfn_vkMapMemory(b.device, src_mem, 0, src_bytes, 0, reinterpret_cast<void **>(&sp)) != VK_SUCCESS || !sp) {
            cleanup();
            return 0;
        }
        for (size_t i = 0; i < src_px; ++i) {
            sp[i * 4 + 0] = src_rgba[i * 4 + 2];
            sp[i * 4 + 1] = src_rgba[i * 4 + 1];
            sp[i * 4 + 2] = src_rgba[i * 4 + 0];
            sp[i * 4 + 3] = src_rgba[i * 4 + 3];
        }
        b.vk.pfn_vkUnmapMemory(b.device, src_mem);
    }

    allocate_image_with_tile_fallback(
        src_tex, 0u,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        src_w, src_h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    dst_tex.is_rt = 1;
    allocate_image_with_tile_fallback(
        dst_tex, 0u,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        dst_w, dst_h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    if (src_tex.image == VK_NULL_HANDLE || dst_tex.image == VK_NULL_HANDLE) {
        cleanup();
        return 0;
    }

    FrameSync &fs = b.frames[b.cur_frame];
    b.vk.pfn_vkResetCommandPool(b.device, fs.cmd_pool, 0);
    if (fs.desc_pool != VK_NULL_HANDLE && b.vk.pfn_vkResetDescriptorPool) {
        b.vk.pfn_vkResetDescriptorPool(b.device, fs.desc_pool, 0);
    }
    fs.dyn_ubo_cursor = 0u;
    fs.ubo_frame_id = UINT64_MAX;
    fs.cached_set0 = VK_NULL_HANDLE;
    fs.cached_set1 = VK_NULL_HANDLE;
    fs.cached_set2 = VK_NULL_HANDLE;

    uint8_t fs_ubo[4448]{};
    float *uc = reinterpret_cast<float *>(fs_ubo);
    const float fsw = static_cast<float>(src_w);
    const float fsh = static_cast<float>(src_h);
    const float fdw = static_cast<float>(dst_w);
    const float fdh = static_cast<float>(dst_h);
    uc[0]  = 1.0f / fsw; uc[1]  = 1.0f / fsh; uc[2]  = fsw;  uc[3]  = fsh;
    uc[4]  = sharpness;  uc[5]  = 0.0f;       uc[6]  = fdw;  uc[7]  = fdh;
    uc[8]  = upscale_enable ? 1.0f : 0.0f;    uc[9]  = 0.0f; uc[10] = 0.0f; uc[11] = 1.0f;
    VkBuffer ub_buf = VK_NULL_HANDLE;
    uint32_t ub_off = alloc_frame_ubo_slice(b, fs_ubo, 4448u, &ub_buf);

    VkDescriptorSetLayout layouts[3] = {b.set0_ubo_layout, b.set1_samp_layout, b.set2_local_layout};
    VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (!alloc_frame_desc_sets(b, layouts, sets) || sets[0] == VK_NULL_HANDLE) {
        cleanup();
        return 0;
    }
    VkDescriptorBufferInfo ubi{ub_buf, 0, 4448u};
    VkDescriptorImageInfo imgs[kMaxSamplers]{};
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        imgs[s] = {b.default_sampler, (s == 0u) ? src_tex.view : b.dummy_white_tex.view,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkDescriptorImageInfo lrs[5]{};
    for (uint32_t i = 0; i < 5u; ++i) {
        lrs[i] = {VK_NULL_HANDLE, b.dummy_white_tex.view,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkWriteDescriptorSet writes[4]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, kMaxSamplers,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, imgs, nullptr, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 5,
                 VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, lrs, nullptr, nullptr};
    b.vk.pfn_vkUpdateDescriptorSets(b.device, 4, writes, 0, nullptr);

    VkCommandBuffer cmd = fs.cmd;
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(cmd, &cbbi);

    auto bar = [&](VkImage img, VkImageLayout old_l, VkImageLayout new_l,
                   VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                   VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
        VkImageMemoryBarrier2 imb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        imb.srcStageMask = ss;
        imb.srcAccessMask = sa;
        imb.dstStageMask = ds;
        imb.dstAccessMask = da;
        imb.oldLayout = old_l;
        imb.newLayout = new_l;
        imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.image = img;
        imb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &imb;
        b.vk.pfn_vkCmdPipelineBarrier2(cmd, &di);
    };

    bar(src_tex.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy up_bic{};
    up_bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    up_bic.imageExtent = {src_w, src_h, 1};
    b.vk.pfn_vkCmdCopyBufferToImage(cmd, src_buf, src_tex.image,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up_bic);
    bar(src_tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);

    bar(dst_tex.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    const uint32_t pre_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    if (b.breadcrumb_mode > 0) {
        emit_breadcrumb_fill(b, cmd, pre_slot, 0x00000100u, 1u | (1u << 30), 1u, 0u);
    }

    VkRenderingAttachmentInfo catt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    catt.imageView = dst_tex.view;
    catt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    catt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    catt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRect2D sc{{0, 0}, {dst_w, dst_h}};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = sc;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &catt;
    ri.pDepthAttachment = nullptr;
    ri.pStencilAttachment = nullptr;
    b.vk.pfn_vkCmdBeginRendering(cmd, &ri);

    VkViewport vp{0.0f, fdh, fdw, -fdh, 0.0f, 1.0f};
    dw8_vk_push_constants_t zero_pc{};
    uint32_t dyn_offs[2] = {ub_off, ub_off};
    b.vk.pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    b.vk.pfn_vkCmdSetViewport(cmd, 0, 1, &vp);
    b.vk.pfn_vkCmdSetScissor(cmd, 0, 1, &sc);
    if (b.vk.pfn_vkCmdSetDepthBias) b.vk.pfn_vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
    if (b.vk.pfn_vkCmdSetStencilReference) {
        b.vk.pfn_vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
    }
    {
        const float zero_bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (b.vk.pfn_vkCmdSetBlendConstants) b.vk.pfn_vkCmdSetBlendConstants(cmd, zero_bc);
        if (b.vk.pfn_vkCmdSetStencilCompareMask) {
            b.vk.pfn_vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
        }
        if (b.vk.pfn_vkCmdSetStencilWriteMask) {
            b.vk.pfn_vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
        }
    }
    b.vk.pfn_vkCmdPushConstants(cmd, b.pipeline_layout,
                                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof(dw8_vk_push_constants_t), &zero_pc);
    b.vk.pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    b.pipeline_layout, 0, 3, sets, 2, dyn_offs);
    b.vk.pfn_vkCmdDraw(cmd, 3u, 1u, 0u, 0u);

    b.vk.pfn_vkCmdEndRendering(cmd);
    const uint32_t post_slot = b.breadcrumb_cursor.fetch_add(1u, std::memory_order_relaxed);
    if (b.breadcrumb_mode > 0) {
        emit_breadcrumb_fill(b, cmd, post_slot, 0x00000101u, 1u | (1u << 30), 1u, 0xBEEF0004u);
    }

    bar(dst_tex.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy rb_bic{};
    rb_bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rb_bic.imageExtent = {dst_w, dst_h, 1};
    b.vk.pfn_vkCmdCopyImageToBuffer(cmd, dst_tex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    dst_buf, 1, &rb_bic);
    b.vk.pfn_vkEndCommandBuffer(cmd);

    b.vk.pfn_vkResetFences(b.device, 1, &fs.in_flight);
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = cmd;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1;
    si2.pCommandBufferInfos = &cbsi;
    if (b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1, &si2, fs.in_flight) == VK_SUCCESS &&
        b.vk.pfn_vkWaitForFences(b.device, 1, &fs.in_flight, VK_TRUE, kFenceTimeoutNs) == VK_SUCCESS) {
        uint8_t *dp = nullptr;
        if (b.vk.pfn_vkMapMemory(b.device, dst_mem, 0, dst_bytes, 0, reinterpret_cast<void **>(&dp)) == VK_SUCCESS && dp) {
            std::vector<uint8_t> bgra(dst_bytes);
            std::memcpy(bgra.data(), dp, dst_bytes);
            b.vk.pfn_vkUnmapMemory(b.device, dst_mem);
            for (size_t i = 0; i < dst_px; ++i) {
                dst_rgba[i * 4 + 0] = bgra[i * 4 + 2];
                dst_rgba[i * 4 + 1] = bgra[i * 4 + 1];
                dst_rgba[i * 4 + 2] = bgra[i * 4 + 0];
                dst_rgba[i * 4 + 3] = bgra[i * 4 + 3];
            }
            ok = true;
        }
    }

    cleanup();
    return ok ? 1 : 0;
}

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
static void dw8_combat_prefault_ring_span(uint8_t *base, uint32_t start_off, uint32_t cap_bytes) {
    if (!base || start_off >= cap_bytes) return;
    volatile uint8_t *vp = reinterpret_cast<volatile uint8_t *>(base);
    for (uint32_t off = start_off; off < cap_bytes; off += 4096u) {
        uint8_t cur = vp[off];
        vp[off] = cur;
    }
    uint32_t last = cap_bytes - 1u;
    if (last >= start_off) {
        uint8_t cur = vp[last];
        vp[last] = cur;
    }
}

static void dw8_combat_free_frame_overflow(dw8::vk::AdrenoBackend &b, dw8::vk::FrameSync &f) {
    using namespace dw8::vk;
    if (!f.overflow_ubos.empty()) {
        for (OverflowDynBuf &ob : f.overflow_ubos) {
            if (ob.ptr && ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, ob.mem);
            if (ob.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, ob.buf, nullptr);
            if (ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, ob.mem, nullptr);
        }
        f.overflow_ubos.clear();
        f.cached_set0 = VK_NULL_HANDLE;
        f.cached_set0_ub0 = VK_NULL_HANDLE;
        f.cached_set0_ub1 = VK_NULL_HANDLE;
        f.cur_vs_ubo_buf = VK_NULL_HANDLE;
        f.cur_vs_ubo_off = 0u;
        f.cur_ps_ubo_buf = VK_NULL_HANDLE;
        f.cur_ps_ubo_off = 0u;
    }
    if (!f.overflow_geoms.empty()) {
        for (OverflowDynBuf &og : f.overflow_geoms) {
            if (og.ptr && og.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, og.mem);
            if (og.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, og.buf, nullptr);
            if (og.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, og.mem, nullptr);
        }
        f.overflow_geoms.clear();
    }
    if (!f.overflow_desc_pools.empty()) {
        for (VkDescriptorPool odp : f.overflow_desc_pools) {
            if (odp != VK_NULL_HANDLE && b.vk.pfn_vkDestroyDescriptorPool) {
                b.vk.pfn_vkDestroyDescriptorPool(b.device, odp, nullptr);
            }
        }
        f.overflow_desc_pools.clear();
        f.cached_set0 = VK_NULL_HANDLE;
        f.cached_set1 = VK_NULL_HANDLE;
        f.cached_set2 = VK_NULL_HANDLE;
    }
}

#if defined(__linux__)
/* Mesa Dozen defers D3D12 ID3D12PipelineState + NVIDIA SASS compilation until the first
 * vkCmdDrawIndexed with concrete dynamic depth-bias, stencil-mask, & index-type state.
 * Touch prewarmed 2D pipelines across all RT/depth format combinations once with a 0x0 scissor
 * during Warmup Battle 1 so deferred driver PSO variants materialize during warmup instead of Battles 3..6. */
static void dw8_combat_prewarm_dzn_pso_variants(dw8::vk::AdrenoBackend &b) {
    using namespace dw8::vk;
    if (b.pso_cache.empty() ||
        b.dummy_white_tex.view == VK_NULL_HANDLE ||
        b.default_sampler == VK_NULL_HANDLE ||
        b.frames[0].cmd_pool == VK_NULL_HANDLE ||
        b.frames[0].desc_pool == VK_NULL_HANDLE ||
        b.frames[0].dyn_ubo_buf == VK_NULL_HANDLE ||
        b.frames[0].dyn_geom_buf == VK_NULL_HANDLE ||
        b.frames[0].dyn_geom_ptr == nullptr ||
        b.frames[0].dyn_geom_cap < 4096u) {
        return;
    }

    auto has_non2d_sampler = [&](uint64_t h64) -> bool {
        if (h64 <= 16ULL) return false;
        for (const auto &sp : b.prewarm_spv) {
            if (sp.second.bytecode_hash64 == h64 &&
                (sp.second.cube_sampler_mask != 0u || sp.second.vol_sampler_mask != 0u)) {
                return true;
            }
        }
        return false;
    };

    struct PassSig {
        uint32_t rt_cnt = 0u;
        VkFormat col[4] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
        VkFormat ds = VK_FORMAT_UNDEFINED;
        bool operator<(const PassSig &o) const {
            if (rt_cnt != o.rt_cnt) return rt_cnt < o.rt_cnt;
            if (ds != o.ds) return ds < o.ds;
            for (int i = 0; i < 4; ++i) {
                if (col[i] != o.col[i]) return col[i] < o.col[i];
            }
            return false;
        }
    };

    std::map<PassSig, std::vector<std::pair<VkPipeline, uint32_t>>> groups;
    for (const auto &kv : b.pso_cache) {
        const PsoKey &k = kv.first;
        if (kv.second == VK_NULL_HANDLE) continue;
        if (has_non2d_sampler(k.vs_hash) || has_non2d_sampler(k.ps_hash)) continue;
        PassSig sig{};
        sig.rt_cnt = std::min<uint32_t>(k.rt_count, 4u);
        bool bad_col = false;
        if (sig.rt_cnt > 0u) {
            sig.col[0] = static_cast<VkFormat>(k.color_format);
            if (sig.col[0] == VK_FORMAT_UNDEFINED) bad_col = true;
            for (uint32_t i = 1u; i < sig.rt_cnt; ++i) {
                sig.col[i] = k.color_formats_mrt[i - 1u]
                                 ? static_cast<VkFormat>(k.color_formats_mrt[i - 1u])
                                 : sig.col[0];
                if (sig.col[i] == VK_FORMAT_UNDEFINED) bad_col = true;
            }
        }
        sig.ds = static_cast<VkFormat>(k.depth_format);
        if (bad_col || (sig.rt_cnt == 0u && sig.ds == VK_FORMAT_UNDEFINED)) continue;
        groups[sig].emplace_back(kv.second, k.prim_topology);
    }
    if (groups.empty()) return;

    struct ScratchAtt {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        bool is_depth = false;
    };
    std::map<std::pair<uint32_t, uint32_t>, ScratchAtt> scratch_atts;
    auto destroy_scratch_atts = [&]() {
        for (auto &kv : scratch_atts) {
            if (kv.second.view != VK_NULL_HANDLE) b.vk.pfn_vkDestroyImageView(b.device, kv.second.view, nullptr);
            if (kv.second.img != VK_NULL_HANDLE) b.vk.pfn_vkDestroyImage(b.device, kv.second.img, nullptr);
            if (kv.second.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, kv.second.mem, nullptr);
        }
        scratch_atts.clear();
    };
    auto get_or_make_att = [&](uint32_t slot, VkFormat fmt, bool is_depth) -> const ScratchAtt * {
        const auto key = std::make_pair(is_depth ? 4u : slot, static_cast<uint32_t>(fmt));
        auto it = scratch_atts.find(key);
        if (it != scratch_atts.end()) {
            return (it->second.view != VK_NULL_HANDLE) ? &it->second : nullptr;
        }
        ScratchAtt att{};
        att.is_depth = is_depth;
        att.aspect = is_depth ? vk_depth_aspect_for_format(fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {4u, 4u, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                             : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (b.vk.pfn_vkCreateImage(b.device, &ici, nullptr, &att.img) == VK_SUCCESS && att.img != VK_NULL_HANDLE) {
            VkMemoryRequirements mr{};
            b.vk.pfn_vkGetImageMemoryRequirements(b.device, att.img, &mr);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = find_memory_type_exact(
                mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.mem_type_dev_local);
            if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &att.mem) == VK_SUCCESS &&
                b.vk.pfn_vkBindImageMemory(b.device, att.img, att.mem, 0) == VK_SUCCESS) {
                VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                ivci.image = att.img;
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                ivci.format = fmt;
                ivci.subresourceRange = {att.aspect, 0u, 1u, 0u, 1u};
                if (b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &att.view) != VK_SUCCESS) {
                    att.view = VK_NULL_HANDLE;
                }
            }
        }
        if (att.view == VK_NULL_HANDLE) {
            if (att.img != VK_NULL_HANDLE) b.vk.pfn_vkDestroyImage(b.device, att.img, nullptr);
            if (att.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, att.mem, nullptr);
            att = ScratchAtt{};
        }
        auto ins = scratch_atts.emplace(key, att);
        return (ins.first->second.view != VK_NULL_HANDLE) ? &ins.first->second : nullptr;
    };

    for (const auto &grp : groups) {
        for (uint32_t i = 0u; i < grp.first.rt_cnt; ++i) {
            (void)get_or_make_att(i, grp.first.col[i], false);
        }
        if (grp.first.ds != VK_FORMAT_UNDEFINED) {
            (void)get_or_make_att(4u, grp.first.ds, true);
        }
    }

    FrameSync &f0 = b.frames[0];
    std::memset(f0.dyn_geom_ptr, 0, 4096u);
    if (b.vk.pfn_vkResetDescriptorPool) {
        b.vk.pfn_vkResetDescriptorPool(b.device, f0.desc_pool, 0);
    }
    f0.cached_set0 = VK_NULL_HANDLE;
    f0.cached_set1 = VK_NULL_HANDLE;
    f0.cached_set2 = VK_NULL_HANDLE;

    VkDescriptorSetLayout layouts[3] = {b.set0_ubo_layout, b.set1_samp_layout, b.set2_local_layout};
    VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = f0.desc_pool;
    dsai.descriptorSetCount = 3u;
    dsai.pSetLayouts = layouts;
    if (b.vk.pfn_vkAllocateDescriptorSets(b.device, &dsai, sets) != VK_SUCCESS) {
        destroy_scratch_atts();
        return;
    }

    VkDescriptorBufferInfo ubi0{f0.dyn_ubo_buf, 0u, 4448u};
    VkDescriptorBufferInfo ubi1{f0.dyn_ubo_buf, 0u, 4448u};
    VkDescriptorImageInfo samp_infos[kMaxSamplers]{};
    for (uint32_t s = 0u; s < kMaxSamplers; ++s) {
        samp_infos[s] = {b.default_sampler, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkDescriptorImageInfo lr_infos[5]{};
    for (uint32_t i = 0u; i < 5u; ++i) {
        lr_infos[i] = {VK_NULL_HANDLE, b.dummy_white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkWriteDescriptorSet writes[4]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi0, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ubi1, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, kMaxSamplers,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, samp_infos, nullptr, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 5u,
                 VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, lr_infos, nullptr, nullptr};
    b.vk.pfn_vkUpdateDescriptorSets(b.device, 4u, writes, 0u, nullptr);

    VkCommandBuffer warm_cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = f0.cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;
    if (b.vk.pfn_vkAllocateCommandBuffers(b.device, &cbai, &warm_cmd) != VK_SUCCESS ||
        warm_cmd == VK_NULL_HANDLE) {
        destroy_scratch_atts();
        return;
    }

    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    b.vk.pfn_vkBeginCommandBuffer(warm_cmd, &cbbi);

    std::vector<VkImageMemoryBarrier2> init_bars;
    for (const auto &kv : scratch_atts) {
        if (kv.second.view == VK_NULL_HANDLE) continue;
        VkImageMemoryBarrier2 bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        bar.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        bar.srcAccessMask = 0;
        if (kv.second.is_depth) {
            bar.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            bar.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            bar.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        } else {
            bar.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            bar.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            bar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = kv.second.img;
        bar.subresourceRange = {kv.second.aspect, 0u, 1u, 0u, 1u};
        init_bars.push_back(bar);
    }
    if (!init_bars.empty()) {
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(init_bars.size());
        dep.pImageMemoryBarriers = init_bars.data();
        b.vk.pfn_vkCmdPipelineBarrier2(warm_cmd, &dep);
    }

    size_t warmed_cnt = 0u;
    for (const auto &grp : groups) {
        const PassSig &sig = grp.first;
        VkRenderingAttachmentInfo col_atts[4]{};
        bool ok = true;
        for (uint32_t i = 0u; i < sig.rt_cnt; ++i) {
            const ScratchAtt *ca = get_or_make_att(i, sig.col[i], false);
            if (!ca) { ok = false; break; }
            col_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            col_atts[i].imageView = ca->view;
            col_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            col_atts[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            col_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        VkRenderingAttachmentInfo ds_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (ok && sig.ds != VK_FORMAT_UNDEFINED) {
            const ScratchAtt *da = get_or_make_att(4u, sig.ds, true);
            if (!da) ok = false;
            else {
                ds_att.imageView = da->view;
                ds_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                ds_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                ds_att.clearValue.depthStencil = {1.0f, 0u};
                ds_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
        }
        if (!ok) continue;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {4u, 4u}};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = sig.rt_cnt;
        ri.pColorAttachments = sig.rt_cnt ? col_atts : nullptr;
        if (sig.ds != VK_FORMAT_UNDEFINED) {
            ri.pDepthAttachment = &ds_att;
            if (vk_format_has_stencil(sig.ds)) {
                ri.pStencilAttachment = &ds_att;
            }
        }
        b.vk.pfn_vkCmdBeginRendering(warm_cmd, &ri);

        VkViewport vp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
        VkRect2D zero_sc{{0, 0}, {0u, 0u}};
        const float bconsts[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        b.vk.pfn_vkCmdSetViewport(warm_cmd, 0u, 1u, &vp);
        b.vk.pfn_vkCmdSetScissor(warm_cmd, 0u, 1u, &zero_sc);
        b.vk.pfn_vkCmdSetDepthBias(warm_cmd, 0.0f, 0.0f, 0.0f);
        b.vk.pfn_vkCmdSetStencilReference(warm_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
        b.vk.pfn_vkCmdSetBlendConstants(warm_cmd, bconsts);
        b.vk.pfn_vkCmdSetStencilCompareMask(warm_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFFFFFFFu);
        b.vk.pfn_vkCmdSetStencilWriteMask(warm_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFFFFFFFu);

        dw8_vk_push_constants_t zpc{};
        b.vk.pfn_vkCmdPushConstants(warm_cmd, b.pipeline_layout,
                                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                    0u, sizeof(zpc), &zpc);
        const uint32_t dyn_offs[2] = {0u, 0u};
        b.vk.pfn_vkCmdBindDescriptorSets(warm_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                         b.pipeline_layout, 0u, 3u, sets, 2u, dyn_offs);
        VkBuffer zero_vbs[5] = {
            f0.dyn_geom_buf, f0.dyn_geom_buf, f0.dyn_geom_buf, f0.dyn_geom_buf, f0.dyn_geom_buf
        };
        VkDeviceSize zero_offs[5] = {0u, 0u, 0u, 0u, 0u};
        b.vk.pfn_vkCmdBindVertexBuffers(warm_cmd, 0u, 5u, zero_vbs, zero_offs);
        b.vk.pfn_vkCmdBindIndexBuffer(warm_cmd, f0.dyn_geom_buf, 0u, VK_INDEX_TYPE_UINT16);

        for (const auto &item : grp.second) {
            b.vk.pfn_vkCmdBindPipeline(warm_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, item.first);
            b.vk.pfn_vkCmdDrawIndexed(warm_cmd, 3u, 1u, 0u, 0, 0u);
            warmed_cnt++;
        }
        /* Also materialize 32-bit index strip-cut variants for triangle-strip PSOs */
        b.vk.pfn_vkCmdBindIndexBuffer(warm_cmd, f0.dyn_geom_buf, 0u, VK_INDEX_TYPE_UINT32);
        for (const auto &item : grp.second) {
            if (item.second == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)) {
                b.vk.pfn_vkCmdBindPipeline(warm_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, item.first);
                b.vk.pfn_vkCmdDrawIndexed(warm_cmd, 3u, 1u, 0u, 0, 0u);
            }
        }

        b.vk.pfn_vkCmdEndRendering(warm_cmd);
    }

    b.vk.pfn_vkEndCommandBuffer(warm_cmd);
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = warm_cmd;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1u;
    si2.pCommandBufferInfos = &cbsi;
    (void)b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1u, &si2, VK_NULL_HANDLE);
    b.vk.pfn_vkDeviceWaitIdle(b.device);
    b.vk.pfn_vkFreeCommandBuffers(b.device, f0.cmd_pool, 1u, &warm_cmd);
    if (b.vk.pfn_vkResetDescriptorPool) {
        b.vk.pfn_vkResetDescriptorPool(b.device, f0.desc_pool, 0);
    }
    destroy_scratch_atts();
    std::fprintf(stderr, "[vk-diag] prewarmed_dzn_pso_variants=%zu/%zu (groups=%zu)\n",
                 warmed_cnt, b.pso_cache.size(), groups.size());
}
#endif

void dw8_combat_vk_request_post_present_drain(uint32_t frames) {
    uint32_t cur = g_combat_soak_post_present_drain_frames.load(std::memory_order_relaxed);
    if (frames > cur) {
        g_combat_soak_post_present_drain_frames.store(frames, std::memory_order_relaxed);
    }
}

void dw8_combat_vk_enable_soak_mmap_shadows(int enable) {
#if defined(__linux__)
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    g_combat_soak_mmap_shadows.store(enable ? 1 : 0, std::memory_order_relaxed);
    if (!enable && !g_combat_soak_tex_mmaps.empty()) {
        for (auto &kv : g_combat_soak_tex_mmaps) {
            if (kv.second.ptr && kv.second.map_len > 0u) {
                (void)munmap(kv.second.ptr, kv.second.map_len);
            }
        }
        g_combat_soak_tex_mmaps.clear();
        g_combat_soak_tex_mmap_bytes = 0u;
    }
#else
    (void)enable;
#endif
}

void dw8_combat_vk_log_soak_diag(uint32_t battle_idx) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    size_t tex_shadow_bytes = 0u;
#if defined(__linux__)
    tex_shadow_bytes += g_combat_soak_tex_mmap_bytes;
#endif
    for (const auto &kv : b.textures) {
        for (const auto &ly : kv.second.shadow_layers) tex_shadow_bytes += ly.capacity();
        for (const auto &sm : kv.second.shadow_extra_mips) tex_shadow_bytes += sm.bytes.capacity();
    }
    size_t buf_shadow_bytes = 0u;
    for (const auto &kv : b.buffers) {
        buf_shadow_bytes += kv.second.shadow.capacity();
    }
    size_t shd_bytes = 0u;
    for (const auto &kv : b.shaders) {
        shd_bytes += kv.second.spv_words.capacity() * 4u + kv.second.bytecode.capacity() * 4u;
    }
    std::fprintf(stderr,
                 "[vk-diag] b=%u tex=%zu(sh=%.2fM) buf=%zu(sh=%.2fM) shd=%zu(%.2fM) vd=%zu pso=%zu spv=%zu samp=%zu pso_miss=%llu\n",
                 battle_idx,
                 b.textures.size(), static_cast<double>(tex_shadow_bytes) / (1024.0 * 1024.0),
                 b.buffers.size(), static_cast<double>(buf_shadow_bytes) / (1024.0 * 1024.0),
                 b.shaders.size(), static_cast<double>(shd_bytes) / (1024.0 * 1024.0),
                 b.vdecls.size(), b.pso_cache.size(), b.prewarm_spv.size(), b.sampler_cache.size(),
                 static_cast<unsigned long long>(b.telemetry.pso_misses));
}

void dw8_combat_vk_drain_deferred_for_soak(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return;

    /* Ensure fixed-capacity static ring buffers (64 MiB DMA ring, 16 MiB SPSC encoder ring,
     * and per-frame 4 MiB UBO / 8 MiB Geom rings) are faulted into VmRSS during Warmup Battle 1
     * rather than lazily faulting 4 KiB pages across Battles 1..6 until ring wrap-around. */
    flush_enc_worker(b);
    static bool s_rings_prefaulted = false;
    if (!s_rings_prefaulted) {
        dw8_combat_prefault_ring_span(b.dma_ring_ptr, 0u, DW8_VK_DMA_RING_BYTES);
        dw8_combat_prefault_ring_span(b.enc_ring.buf, 0u, b.enc_ring.capacity);
    }

    if (!b.recording_frame) {
        if (b.vk.pfn_vkDeviceWaitIdle) {
            b.vk.pfn_vkDeviceWaitIdle(b.device);
        }
#if defined(__linux__)
        static bool s_dzn_variants_warmed = false;
        if (!s_dzn_variants_warmed &&
            g_combat_soak_mmap_shadows.load(std::memory_order_relaxed) != 0 &&
            !ops_env_truthy("DW8_VK_VALIDATION")) {
            s_dzn_variants_warmed = true;
            dw8_combat_prewarm_dzn_pso_variants(b);
        }
#endif
        for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
            FrameSync &f = b.frames[i];
            if (!s_rings_prefaulted) {
                dw8_combat_prefault_ring_span(f.dyn_ubo_ptr, 0u, f.dyn_ubo_cap);
                dw8_combat_prefault_ring_span(f.dyn_geom_ptr, 0u, f.dyn_geom_cap);
            }
            flush_deferred_destroys(b, f);
            dw8_combat_free_frame_overflow(b, f);
        }
        s_rings_prefaulted = true;
    } else {
        for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
            FrameSync &f = b.frames[i];
            if (i == b.cur_frame) {
                if (!s_rings_prefaulted) {
                    dw8_combat_prefault_ring_span(f.dyn_ubo_ptr, (f.dyn_ubo_cursor + 4095u) & ~4095u, f.dyn_ubo_cap);
                    dw8_combat_prefault_ring_span(f.dyn_geom_ptr, (f.dyn_geom_cursor + 4095u) & ~4095u, f.dyn_geom_cap);
                }
                continue;
            }
            if (f.in_flight != VK_NULL_HANDLE && b.vk.pfn_vkWaitForFences) {
                (void)b.vk.pfn_vkWaitForFences(b.device, 1, &f.in_flight, VK_TRUE, kFenceTimeoutNs);
            }
            if (!s_rings_prefaulted) {
                dw8_combat_prefault_ring_span(f.dyn_ubo_ptr, 0u, f.dyn_ubo_cap);
                dw8_combat_prefault_ring_span(f.dyn_geom_ptr, 0u, f.dyn_geom_cap);
            }
            flush_deferred_destroys(b, f);
            dw8_combat_free_frame_overflow(b, f);
        }
        s_rings_prefaulted = true;
    }
}
#endif

} /* extern "C" */
