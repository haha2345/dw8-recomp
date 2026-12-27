#include "ktgl_hook.h"
#include "../core/cpu.h"
#include "../core/mem.h"
#include "../hooks/dw8_hooks.h"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

extern "C" {
DW8_WEAK_ORIG void L_0047E450_orig(CPU *c);
DW8_WEAK_ORIG void L_0047CCA0_orig(CPU *c);
DW8_WEAK_ORIG void L_00551BC0_orig(CPU *c);
DW8_WEAK_ORIG void L_0047D760_orig(CPU *c);
DW8_WEAK_ORIG void L_00546890_orig(CPU *c);
DW8_WEAK_ORIG void L_0054C060_orig(CPU *c);
DW8_WEAK_ORIG void L_00820100_orig(CPU *c);
DW8_WEAK_ORIG void L_009B7620_orig(CPU *c);
__attribute__((weak)) dw8_lifted_fn dw8_dispatch_find_lifted(uint32_t va);
}

namespace {

constexpr uint32_t kTextMinVA  = 0x00401000u;
constexpr uint32_t kRdataMinVA = 0x009D3000u;
constexpr uint32_t kRdataMaxVA = 0x00A4A000u;
constexpr uint32_t kDataMinVA  = 0x00A4A000u;
constexpr uint32_t kDataMaxVA  = 0x00D2D000u;

/* Verified DW8 PC (Launch.exe) graphics quality globals.
 * Polarity verified in L_009CA760 (preset 0=High, 1=Medium, 2=Low), L_009C8180
 * (INI loader), L_009C8630 (INI saver), L_008FE799, L_00408E65, L_00439B68,
 * L_007C76B0, L_0088972F, L_009BCF52, L_00632CAF, L_009BCDD0, L_0088977C,
 * L_0040307D, and L_0063B833:
 *   0 = highest / ON for ALL 7 globals (including Shadow 0=ON, 1=OFF). */
constexpr uint32_t kGuestCharQualityVA   = 0x00ABBAA0u; /* Character: 0->150/0.67f, 1->100, 2->50 */
constexpr uint32_t kGuestFogQualityVA    = 0x00ABBAA4u; /* Fog:       0->1.0f, 1->0.5f, 2->0.25f */
constexpr uint32_t kGuestLodQualityVA    = 0x00ABBAA8u; /* LOD:       0->LOD0([esi+0xf8]=0), 2->LOD1 */
constexpr uint32_t kGuestTexQualityVA    = 0x00ABBAACu; /* Texture:   0->mip/1, 1->mip/2, 2->mip/4 */
constexpr uint32_t kGuestShadowQualityVA = 0x00ABBAB0u; /* Shadow:    0->ON/High, 1->OFF/Low (binary) */
constexpr uint32_t kGuestShaderQualityVA = 0x00ABBAB4u; /* Shader:    0->High([esi+0x100]=0), 2->Low */
constexpr uint32_t kGuestPostQualityVA   = 0x00ABBABCu; /* PostEffect:0->ON/High, 2->OFF/Low */
constexpr uint32_t kGuestQualitySpan     = (kGuestPostQualityVA + 4u) - kGuestCharQualityVA;

constexpr float kRefAspect16x9 = 16.0f / 9.0f;
constexpr float kDefOutW       = 3040.0f;
constexpr float kDefOutH       = 1904.0f;

struct KtglState {
    std::mutex mtx;
    int initialized = 0;
    uint32_t out_w = 3040u;
    uint32_t out_h = 1904u;
    dw8_ktgl_pass_kind_t cur_pass = DW8_KTGL_PASS_UNKNOWN;
    int scene_3d_ended = 0;
    int hex_dof_active = 0;
    int hor_plus_enabled = 0;
    int hex_dof_replace_enabled = 0;
    int ultra_quality_enabled = 1;
    int force_orig = 0;
    float lod_scale = 1.65f;

    dw8_ktgl_const_state_t consts{};
    dw8_ktgl_frame_stats_t stats{};
    dw8_ktgl_hook_desc_t descs[8]{};
    size_t desc_count = 0;

    dw8_lifted_fn orig_shadow_lsp   = nullptr;
    dw8_lifted_fn orig_model_chan   = nullptr;
    dw8_lifted_fn orig_gbuffer_acc  = nullptr;
    dw8_lifted_fn orig_effect_chan  = nullptr;
    dw8_lifted_fn orig_post_sys     = nullptr;
    dw8_lifted_fn orig_hex_dof      = nullptr;
    dw8_lifted_fn orig_prim_trans2d = nullptr;
    dw8_lifted_fn orig_ultra_lod    = nullptr;
};

KtglState g_ktgl;

int env_truthy(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0] || std::strcmp(v, "0") == 0) return 0;
    return 1;
}

int env_enabled_default_on(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return 1;
    return std::strcmp(v, "0") != 0 ? 1 : 0;
}

float env_float_clamped(const char *name, float def_val, float min_val, float max_val) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return def_val;
    char *end = nullptr;
    float parsed = std::strtof(v, &end);
    if (end == v || !std::isfinite(parsed)) return def_val;
    if (parsed < min_val) return min_val;
    if (parsed > max_val) return max_val;
    return parsed;
}

inline void enforce_ultra_quality_globals() {
    if (!g_dw8_mem_base || !g_ktgl.ultra_quality_enabled || g_ktgl.force_orig) return;
    if (dw8_hook_is_disabled("KTGL_ULTRA_LOD_CROWD")) return;
    if (dw8_mem_check_guest_range(kGuestCharQualityVA, kGuestQualitySpan) != 0) return;

    wr32(GVA(kGuestCharQualityVA),   0u);
    wr32(GVA(kGuestFogQualityVA),    0u);
    wr32(GVA(kGuestLodQualityVA),    0u);
    wr32(GVA(kGuestTexQualityVA),    0u);
    wr32(GVA(kGuestShadowQualityVA), 0u);
    wr32(GVA(kGuestShaderQualityVA), 0u);
    wr32(GVA(kGuestPostQualityVA),   0u);
    g_ktgl.stats.ultra_quality_enforced++;
}

inline float get_hor_plus_ratio() {
    const float cur_aspect = (g_ktgl.out_h > 0u)
                                 ? (static_cast<float>(g_ktgl.out_w) / static_cast<float>(g_ktgl.out_h))
                                 : (kDefOutW / kDefOutH);
    if (cur_aspect <= 0.1f || !std::isfinite(cur_aspect)) return 1.0f;
    return kRefAspect16x9 / cur_aspect;
}

/* Tightly identify a 16:9 D3D9 LH/RH perspective projection matrix in either
 * row-major (v * M) or column-major (transposed M^T * v) layout.
 * Rejects ortho, UI, view, rotation, light, and affine skinning/bone matrices. */
bool is_d3d9_persp_16x9(const float *m) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) return false;
    }

    const float ax = std::fabs(m[0]);   /* m[0][0] = yScale / aspect */
    const float ay = std::fabs(m[5]);   /* m[1][1] = yScale = cot(fovY/2) */
    if (ax < 0.25f || ax > 6.0f || ay < 0.30f || ay > 8.0f) return false;
    if (std::fabs(m[15]) > 1e-4f) return false; /* reject ortho/affine (m[3][3] == 1) */

    const float aspect = ay / ax;
    if (aspect < 1.70f || aspect > 1.85f) return false;

    const float m10_abs = std::fabs(m[10]);
    if (m10_abs < 0.95f || m10_abs > 1.15f) return false;

    /* Shared zero entries for both row-major and column-major D3D9 perspective */
    if (std::fabs(m[1]) > 1e-4f || std::fabs(m[3]) > 1e-4f ||
        std::fabs(m[4]) > 1e-4f || std::fabs(m[7]) > 1e-4f) {
        return false;
    }

    /* Row-major D3D9 perspective (D3DXMatrixPerspectiveFovLH / RH):
     *   m[10] = zf/(zf-zn) (LH) or zf/(zn-zf) (RH)
     *   m[11] = +1 (LH) or -1 (RH)   => m[10]*m[11] > 0
     *   m[14] = -zn*zf/(zf-zn) < 0 (LH) or zn*zf/(zn-zf) < 0 (RH) */
    const bool row_major_ok =
        (std::fabs(m[2])  <= 1e-4f) &&
        (std::fabs(m[6])  <= 1e-4f) &&
        (std::fabs(m[8])  <= 1e-3f) && /* allow small sub-pixel TAA jitter */
        (std::fabs(m[9])  <= 1e-3f) &&
        (std::fabs(m[12]) <= 1e-4f) &&
        (std::fabs(m[13]) <= 1e-4f) &&
        (std::fabs(std::fabs(m[11]) - 1.0f) <= 0.01f) &&
        ((m[10] * m[11]) > 0.0f) &&
        (m[14] < -1e-3f);
    if (row_major_ok) return true;

    /* Column-major (transposed) D3D9 perspective uploaded to VS constants:
     *   m[14] = +1 (LH) or -1 (RH)   => m[10]*m[14] > 0
     *   m[11] = -zn*zf/(zf-zn) < 0 (LH) or zn*zf/(zn-zf) < 0 (RH) */
    const bool col_major_ok =
        (std::fabs(m[2])  <= 1e-3f) && /* allow small sub-pixel TAA jitter */
        (std::fabs(m[6])  <= 1e-3f) &&
        (std::fabs(m[8])  <= 1e-4f) &&
        (std::fabs(m[9])  <= 1e-4f) &&
        (std::fabs(m[12]) <= 1e-4f) &&
        (std::fabs(m[13]) <= 1e-4f) &&
        (std::fabs(std::fabs(m[14]) - 1.0f) <= 0.01f) &&
        ((m[10] * m[14]) > 0.0f) &&
        (m[11] < -1e-3f);
    return col_major_ok;
}

uint32_t read_guest_u32(uint32_t va) {
    if (!g_dw8_mem_base) return 0u;
    uint32_t val = 0u;
    std::memcpy(&val, g_dw8_mem_base + va, sizeof(val));
    return val;
}

/* Locate MSVC x86 RTTI CompleteObjectLocator + vtable for mangled TypeDescriptor name */
uint32_t find_rtti_vtable_slot(const char *rtti_name, uint32_t slot_idx, uint32_t *out_vtable_va) {
    if (out_vtable_va) *out_vtable_va = 0u;
    if (!g_dw8_mem_base || !rtti_name || !rtti_name[0]) return 0u;

    const size_t name_len = std::strlen(rtti_name) + 1u; /* include NUL */
    const uint8_t *base = g_dw8_mem_base;

    /* 1. Find mangled name inside .data (TypeDescriptor.name sits at td_va + 8) */
    uint32_t td_va = 0u;
    for (uint32_t va = kDataMinVA + 8u; va + name_len <= kDataMaxVA; ++va) {
        if (base[va] == static_cast<uint8_t>(rtti_name[0]) &&
            std::memcmp(base + va, rtti_name, name_len) == 0) {
            td_va = va - 8u;
            break;
        }
    }
    if (!td_va) return 0u;

    /* 2. Scan .rdata for CompleteObjectLocator (sig=0, pTypeDescriptor at +0x0C) */
    uint32_t col_va = 0u;
    for (uint32_t va = kRdataMinVA; va + 20u <= kRdataMaxVA; va += 4u) {
        uint32_t p_td = read_guest_u32(va + 12u);
        if (p_td == td_va && read_guest_u32(va) == 0u) {
            uint32_t off = read_guest_u32(va + 4u);
            if (off == 0u) { /* primary vtable */
                col_va = va;
                break;
            }
        }
    }
    if (!col_va) return 0u;

    /* 3. Scan .rdata for slot[-1] == col_va -> vtable starts right after it */
    for (uint32_t va = kRdataMinVA; va + 8u + slot_idx * 4u <= kRdataMaxVA; va += 4u) {
        if (read_guest_u32(va) == col_va) {
            uint32_t vt = va + 4u;
            uint32_t fn = read_guest_u32(vt + slot_idx * 4u);
            if (fn >= kTextMinVA && fn < kRdataMinVA) {
                if (out_vtable_va) *out_vtable_va = vt;
                return fn;
            }
        }
    }
    return 0u;
}

/* Helper to obtain the real underlying lifted L_XXXXXXXX original function */
static inline dw8_lifted_fn get_real_orig(size_t idx, dw8_lifted_fn &orig_slot) {
    if (!orig_slot && idx < g_ktgl.desc_count && dw8_dispatch_find_lifted) {
        orig_slot = dw8_dispatch_find_lifted(g_ktgl.descs[idx].target_va);
    }
    return orig_slot;
}

/* Hook wrappers preserving _orig fallback on every boundary */
void hook_shadow_lsp(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_SHADOW_LSP);
    dw8_lifted_fn real_orig = get_real_orig(0u, g_ktgl.orig_shadow_lsp);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[0].target_va, real_orig);
    if (fn && fn != hook_shadow_lsp) fn(c);
    else if (real_orig) real_orig(c);
}

void hook_model_chan(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
    dw8_lifted_fn real_orig = get_real_orig(1u, g_ktgl.orig_model_chan);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[1].target_va, real_orig);
    if (fn && fn != hook_model_chan) fn(c);
    else if (real_orig) real_orig(c);
}

void hook_gbuffer_acc(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
    dw8_lifted_fn real_orig = get_real_orig(2u, g_ktgl.orig_gbuffer_acc);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[2].target_va, real_orig);
    if (fn && fn != hook_gbuffer_acc) fn(c);
    else if (real_orig) real_orig(c);
}

void hook_effect_chan(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_EFFECT);
    dw8_lifted_fn real_orig = get_real_orig(3u, g_ktgl.orig_effect_chan);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[3].target_va, real_orig);
    if (fn && fn != hook_effect_chan) fn(c);
    else if (real_orig) real_orig(c);
}

void hook_post_effect_sys(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
    dw8_lifted_fn real_orig = get_real_orig(4u, g_ktgl.orig_post_sys);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[4].target_va, real_orig);
    if (fn && fn != hook_post_effect_sys) fn(c);
    else if (real_orig) real_orig(c);
    g_ktgl.hex_dof_active = 0;
}

void hook_hex_dof_base(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
    if (g_ktgl.hex_dof_replace_enabled &&
        !dw8_hook_is_disabled("KTGL_HEX_DOF") &&
        !dw8_hook_is_disabled("KTGL_POST_EFFECT")) {
        /* Replace multi-pass high-bandwidth HexDOF with single-pass mobile HexDOF flag.
         * vk_adreno consumes dw8_ktgl_is_hex_dof_active() and binds DW8_VK_BUILTIN_FS_HEX_DOF_FAST.
         * 0x0054C060 is __thiscall with `ret 0xc` (pop 4B retaddr + 12B args = 16B). */
        g_ktgl.hex_dof_active = 1;
        g_ktgl.stats.hex_dof_replaced++;
        if (c) {
            c->eax = 1u;
            c->esp += 16u;
        }
        return;
    }
    dw8_lifted_fn real_orig = get_real_orig(5u, g_ktgl.orig_hex_dof);
    if (real_orig && real_orig != hook_hex_dof_base) real_orig(c);
}

void hook_prim_trans2d(CPU *c) {
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
    dw8_lifted_fn real_orig = get_real_orig(6u, g_ktgl.orig_prim_trans2d);
    dw8_lifted_fn fn = dw8_resolve_hook(g_ktgl.descs[6].target_va, real_orig);
    if (fn && fn != hook_prim_trans2d) fn(c);
    else if (real_orig) real_orig(c);
}

/* Clean Hook on L_009B7620 (graphics settings lazy initializer, returns 0x00ABBA80).
 * After the original initializer sets DW8 defaults (mostly 1 = Normal), pin all 7
 * verified quality globals to 0 (High / ON) when ultra quality is enabled. */
void hook_ultra_lod_crowd(CPU *c) {
    dw8_lifted_fn real_orig = get_real_orig(7u, g_ktgl.orig_ultra_lod);
    if (real_orig && real_orig != hook_ultra_lod_crowd) {
        real_orig(c);
    }
    enforce_ultra_quality_globals();
}

inline void mark_dirty_range(uint64_t *bits, uint16_t &dmin, uint16_t &dmax,
                             uint8_t &any, uint32_t start, uint32_t count, uint32_t limit) {
    if (start >= limit || count == 0u) return;
    uint32_t end = start + count;
    if (end > limit) end = limit;
    if (!any) {
        dmin = static_cast<uint16_t>(start);
        dmax = static_cast<uint16_t>(end);
        any = 1u;
    } else {
        if (start < dmin) dmin = static_cast<uint16_t>(start);
        if (end > dmax) dmax = static_cast<uint16_t>(end);
    }
    for (uint32_t r = start; r < end; ++r) {
        bits[r >> 6] |= (uint64_t(1) << (r & 63u));
    }
}

} // namespace

extern "C" {

int dw8_ktgl_hook_init(void) {
    std::lock_guard<std::mutex> lk(g_ktgl.mtx);
    if (g_ktgl.initialized) return static_cast<int>(g_ktgl.desc_count);

    g_ktgl.force_orig = env_truthy("DW8_FORCE_ORIG");
    /* Default OFF: Hor+ modifies VS Proj without PS InvViewProj (breaks deferred lighting alignment).
     * Default OFF: HexDOF replace hijacks subsequent CPostEffectSystem draws incl. HDR Tone-Mapping. */
    g_ktgl.hor_plus_enabled = env_truthy("DW8_ENABLE_HOR_PLUS") && !g_ktgl.force_orig;
    g_ktgl.hex_dof_replace_enabled = env_truthy("DW8_ENABLE_HEX_DOF_REPLACE") && !g_ktgl.force_orig;
    g_ktgl.ultra_quality_enabled = env_enabled_default_on("DW8_ULTRA_QUALITY") && !g_ktgl.force_orig;
    g_ktgl.lod_scale = env_float_clamped("DW8_LOD_SCALE", 1.65f, 0.5f, 4.0f);

    struct ChannelSpec {
        const char   *hook_name;
        const char   *rtti_mangled;
        uint32_t      slot_idx;
        uint32_t      default_va;
        uint32_t      default_vt;
        const uint8_t pat[16];
        const char   *mask;
        dw8_lifted_fn hook_fn;
        dw8_lifted_fn *orig_slot;
        dw8_lifted_fn weak_orig;
    };

    g_ktgl.orig_shadow_lsp   = L_0047E450_orig;
    g_ktgl.orig_model_chan   = L_0047CCA0_orig;
    g_ktgl.orig_gbuffer_acc  = L_00551BC0_orig;
    g_ktgl.orig_effect_chan  = L_0047D760_orig;
    g_ktgl.orig_post_sys     = L_00546890_orig;
    g_ktgl.orig_hex_dof      = L_0054C060_orig;
    g_ktgl.orig_prim_trans2d = L_00820100_orig;
    g_ktgl.orig_ultra_lod    = L_009B7620_orig;

    const ChannelSpec specs[8] = {
        {
            "KTGL_SHADOW_LSP",
            ".?AVCCascadeLSPShadowMapChannel@ktgl@@",
            2u, 0x0047E450u, 0x00A1D55Cu,
            {0x55,0x8B,0xEC,0x83,0xEC,0x08,0x56,0x57,0x8B,0xF9,0x8B,0x47,0x08,0x8B,0x77,0x10},
            "xxxxxxxxxxxxxxxx",
            hook_shadow_lsp, &g_ktgl.orig_shadow_lsp, L_0047E450_orig
        },
        {
            "KTGL_MODEL_GBUFFER",
            ".?AVCModelObjectChannel@ktgl@@",
            2u, 0x0047CCA0u, 0x00A1D4C4u,
            {0x56,0x8B,0xF1,0x8B,0x46,0x0C,0x33,0xC9,0x39,0x48,0x04,0x0F,0x94,0xC1,0x03,0xC9},
            "xxxxxxxxxxxxxxxx",
            hook_model_chan, &g_ktgl.orig_model_chan, L_0047CCA0_orig
        },
        {
            "KTGL_MODEL_GBUFFER",
            ".?AVCGBufferAccessory@ktgl@@",
            6u, 0x00551BC0u, 0x00A1FAF8u,
            {0x55,0x8B,0xEC,0x83,0xE4,0xF8,0x83,0xEC,0x4C,0x8B,0x45,0x08,0x53,0x8B,0x58,0x18},
            "xxxxxxxxxxxxxxxx",
            hook_gbuffer_acc, &g_ktgl.orig_gbuffer_acc, L_00551BC0_orig
        },
        {
            "KTGL_EFFECT",
            ".?AVCEffectChannel@ktgl@@",
            2u, 0x0047D760u, 0x00A1D4F0u,
            {0x55,0x8B,0xEC,0x51,0x53,0x56,0x8B,0xF1,0x83,0x7E,0x18,0x00,0x57,0x74,0x6E,0x8B},
            "xxxxxxxxxxxxxxxx",
            hook_effect_chan, &g_ktgl.orig_effect_chan, L_0047D760_orig
        },
        {
            "KTGL_POST_EFFECT",
            ".?AVCPostEffectSystem@ktgl@@",
            3u, 0x00546890u, 0x00A1F02Cu,
            {0x55,0x8B,0xEC,0x83,0xEC,0x08,0x53,0x56,0x89,0x4D,0xF8,0x8D,0x71,0x18,0x8B,0x49},
            "xxxxxxxxxxxxxxxx",
            hook_post_effect_sys, &g_ktgl.orig_post_sys, L_00546890_orig
        },
        {
            "KTGL_HEX_DOF",
            ".?AVCPostEffectFunctorRenderHexDOFBase@ktgl@@",
            7u, 0x0054C060u, 0x00A1F3ACu,
            {0x55,0x8B,0xEC,0x83,0xE4,0xF8,0x81,0xEC,0xF4,0x00,0x00,0x00,0xA1,0x00,0x00,0x00},
            "xxxxxxxxxxxxx???",
            hook_hex_dof_base, &g_ktgl.orig_hex_dof, L_0054C060_orig
        },
        {
            "KTGL_UI_2D",
            ".?AVCPrimVSTrans2D@@",
            1u, 0x00820100u, 0x00A137CCu,
            {0x51,0x56,0x8B,0xF1,0xD9,0x46,0x0C,0xD9,0x5C,0x24,0x04,0xD9,0x44,0x24,0x04,0xDD},
            "xxxxxxxxxxxxxxxx",
            hook_prim_trans2d, &g_ktgl.orig_prim_trans2d, L_00820100_orig
        },
        {
            "KTGL_ULTRA_LOD_CROWD",
            nullptr,
            0u, 0x009B7620u, 0u,
            {0xB8,0x0F,0x00,0x00,0x00,0xA3,0x84,0xBA,0xAB,0x00,0xA3,0x88,0xBA,0xAB,0x00,0xA3},
            "xxxxxxxxxxxxxxxx",
            hook_ultra_lod_crowd, &g_ktgl.orig_ultra_lod, L_009B7620_orig
        },
    };

    int installed = 0;
    g_ktgl.stats.hooks_installed_mask = 0u;
    g_ktgl.stats.hooks_disabled_mask = 0u;
    g_ktgl.stats.lod_hooks_active = 0u;
    g_ktgl.desc_count = 8u;

    for (size_t i = 0; i < 8u; ++i) {
        const auto &sp = specs[i];
        uint32_t vt = 0u;
        uint32_t va = sp.rtti_mangled ? find_rtti_vtable_slot(sp.rtti_mangled, sp.slot_idx, &vt) : 0u;
        if (!va) {
            va = dw8_pattern_scan(kTextMinVA, kRdataMinVA, sp.pat, sp.mask);
        }
        if (!va) va = sp.default_va;
        if (!vt) vt = sp.default_vt;

        auto &d = g_ktgl.descs[i];
        d.name = sp.hook_name;
        d.rtti_mangled = sp.rtti_mangled;
        d.vtable_va = vt;
        d.slot_index = sp.slot_idx;
        d.target_va = va;
        d.disabled = dw8_hook_is_disabled(sp.hook_name);

        if (sp.orig_slot && *sp.orig_slot == nullptr && dw8_dispatch_find_lifted) {
            *sp.orig_slot = dw8_dispatch_find_lifted(va);
        }

        if (dw8_register_hook(sp.hook_name, va, sp.hook_fn, sp.orig_slot) == 0) {
            d.installed = 1;
            g_ktgl.stats.hooks_installed_mask |= (1u << i);
            ++installed;
        } else {
            d.installed = 0;
        }
        if (d.disabled) {
            g_ktgl.stats.hooks_disabled_mask |= (1u << i);
        }
    }

    if (g_ktgl.descs[7].installed && !g_ktgl.descs[7].disabled &&
        g_ktgl.ultra_quality_enabled && !g_ktgl.force_orig) {
        g_ktgl.stats.lod_hooks_active = 1u;
    }

    enforce_ultra_quality_globals();

    g_ktgl.initialized = 1;
    return installed;
}

void dw8_ktgl_hook_shutdown(void) {
    std::lock_guard<std::mutex> lk(g_ktgl.mtx);
    g_ktgl.initialized = 0;
}

void dw8_ktgl_begin_frame(uint32_t out_w, uint32_t out_h) {
    g_ktgl.out_w = out_w ? out_w : 3040u;
    g_ktgl.out_h = out_h ? out_h : 1904u;
    g_ktgl.cur_pass = DW8_KTGL_PASS_UNKNOWN;
    g_ktgl.scene_3d_ended = 0;
    g_ktgl.hex_dof_active = 0;
    if (!g_ktgl.initialized) {
        g_ktgl.force_orig = env_truthy("DW8_FORCE_ORIG");
        g_ktgl.ultra_quality_enabled = env_enabled_default_on("DW8_ULTRA_QUALITY") && !g_ktgl.force_orig;
    }
    enforce_ultra_quality_globals();
}

void dw8_ktgl_end_frame(void) {
    g_ktgl.scene_3d_ended = 1;
    g_ktgl.hex_dof_active = 0;
}

void dw8_ktgl_enter_pass(dw8_ktgl_pass_kind_t pass) {
    if (pass != DW8_KTGL_PASS_POST_EFFECT) {
        g_ktgl.hex_dof_active = 0;
    }
    if (g_ktgl.cur_pass == pass) return;
    g_ktgl.cur_pass = pass;
    switch (pass) {
    case DW8_KTGL_PASS_SHADOW_LSP:
        g_ktgl.stats.shadow_passes++;
        break;
    case DW8_KTGL_PASS_GBUFFER_MODEL:
        g_ktgl.stats.model_gbuffer_passes++;
        break;
    case DW8_KTGL_PASS_EFFECT:
        g_ktgl.stats.effect_passes++;
        break;
    case DW8_KTGL_PASS_POST_EFFECT:
        g_ktgl.stats.post_effect_passes++;
        g_ktgl.scene_3d_ended = 1;
        break;
    case DW8_KTGL_PASS_UI_2D:
        g_ktgl.scene_3d_ended = 1;
        g_ktgl.hex_dof_active = 0;
        break;
    default:
        break;
    }
}

dw8_ktgl_pass_kind_t dw8_ktgl_get_current_pass(void) {
    return g_ktgl.cur_pass;
}

int dw8_ktgl_is_3d_scene_ended(void) {
    return g_ktgl.scene_3d_ended;
}

int dw8_ktgl_is_ui_pass(void) {
    return g_ktgl.cur_pass == DW8_KTGL_PASS_UI_2D ? 1 : 0;
}

int dw8_ktgl_is_hex_dof_active(void) {
    /* Consume-once when enabled so HexDOF cannot pollute subsequent Bloom/Tone-Map passes */
    int v = g_ktgl.hex_dof_active;
    g_ktgl.hex_dof_active = 0;
    return v;
}

int dw8_ktgl_on_set_transform(uint32_t state_type, const float *mat4x4, float *out_fixed_mat4x4) {
    /* D3DTS_PROJECTION == 3 */
    if (state_type != 3u || !mat4x4 || !out_fixed_mat4x4) return 0;
    std::memcpy(out_fixed_mat4x4, mat4x4, 16u * sizeof(float));

    if (!g_ktgl.hor_plus_enabled || g_ktgl.force_orig || dw8_hook_is_disabled("KTGL_HOR_PLUS")) {
        return 0;
    }
    if (g_ktgl.cur_pass == DW8_KTGL_PASS_UI_2D ||
        g_ktgl.cur_pass == DW8_KTGL_PASS_POST_EFFECT ||
        g_ktgl.cur_pass == DW8_KTGL_PASS_SHADOW_LSP) {
        return 0;
    }
    if (!is_d3d9_persp_16x9(mat4x4)) {
        return 0;
    }

    /* Hor+ correction for 16:10 (3040x1904) vs DW8's 16:9 baseline projection:
     * keep vertical FOV constant (m[1][1]), scale horizontal cotangent m[0][0] by (16/9)/(out_w/out_h). */
    const float ratio = get_hor_plus_ratio();
    if (ratio < 0.999f || ratio > 1.001f) {
        out_fixed_mat4x4[0] *= ratio;
        g_ktgl.stats.hor_plus_proj_fixes++;
        return 1;
    }
    return 0;
}

int dw8_ktgl_adjust_vs_proj_constants(uint32_t start, const float *in_vec4,
                                      uint32_t count, float *out_vec4) {
    (void)start;
    if (!in_vec4 || !out_vec4 || count == 0u) return 0;
    if (in_vec4 != out_vec4) {
        std::memcpy(out_vec4, in_vec4, static_cast<size_t>(count) * 4u * sizeof(float));
    }
    if (count < 4u || !g_ktgl.hor_plus_enabled || g_ktgl.force_orig ||
        dw8_hook_is_disabled("KTGL_HOR_PLUS")) {
        return 0;
    }
    if (g_ktgl.cur_pass != DW8_KTGL_PASS_GBUFFER_MODEL &&
        g_ktgl.cur_pass != DW8_KTGL_PASS_EFFECT) {
        return 0;
    }

    const float ratio = get_hor_plus_ratio();
    if (ratio >= 0.999f && ratio <= 1.001f) {
        return 0;
    }

    int adjusted = 0;
    for (uint32_t i = 0u; i + 4u <= count; ) {
        const float *m = out_vec4 + static_cast<size_t>(i) * 4u;
        if (is_d3d9_persp_16x9(m)) {
            out_vec4[static_cast<size_t>(i) * 4u] *= ratio;
            g_ktgl.stats.vs_hor_plus_fixes++;
            adjusted = 1;
            i += 4u;
        } else {
            i += 1u;
        }
    }
    return adjusted;
}

void dw8_ktgl_notify_draw(int has_rhw_decl, uint32_t primitive_count) {
    if (has_rhw_decl) {
        if (g_ktgl.cur_pass != DW8_KTGL_PASS_UI_2D) {
            dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
        }
        g_ktgl.stats.ui_2d_draws++;
    } else if (g_ktgl.cur_pass == DW8_KTGL_PASS_UNKNOWN && primitive_count > 0u) {
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
    }
}

void dw8_ktgl_const_set_vs_f(uint32_t start, const float *data, uint32_t count) {
    if (!data || count == 0u || start >= 256u) return;
    if (start + count > 256u) count = 256u - start;
    float *dst = &g_ktgl.consts.vs_c[start][0];
    std::memcpy(dst, data, count * 4u * sizeof(float));
    if (g_ktgl.hor_plus_enabled && !g_ktgl.force_orig &&
        !dw8_hook_is_disabled("KTGL_HOR_PLUS") &&
        (g_ktgl.cur_pass == DW8_KTGL_PASS_GBUFFER_MODEL ||
         g_ktgl.cur_pass == DW8_KTGL_PASS_EFFECT)) {
        dw8_ktgl_adjust_vs_proj_constants(start, dst, count, dst);
    }
    mark_dirty_range(g_ktgl.consts.dirty_vs_f, g_ktgl.consts.dirty_vs_min,
                     g_ktgl.consts.dirty_vs_max, g_ktgl.consts.vs_dirty_any, start, count, 256u);
    g_ktgl.consts.vs_generation++;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_const_set_ps_f(uint32_t start, const float *data, uint32_t count) {
    if (!data || count == 0u || start >= 224u) return;
    if (start + count > 224u) count = 224u - start;
    std::memcpy(&g_ktgl.consts.ps_c[start][0], data, count * 4u * sizeof(float));
    mark_dirty_range(g_ktgl.consts.dirty_ps_f, g_ktgl.consts.dirty_ps_min,
                     g_ktgl.consts.dirty_ps_max, g_ktgl.consts.ps_dirty_any, start, count, 224u);
    g_ktgl.consts.ps_generation++;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_const_set_vs_i(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    if (start + count > 16u) count = 16u - start;
    std::memcpy(&g_ktgl.consts.vs_i[start][0], data, count * 4u * sizeof(int32_t));
    g_ktgl.consts.vs_aux_dirty = 1u;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_const_set_ps_i(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    if (start + count > 16u) count = 16u - start;
    std::memcpy(&g_ktgl.consts.ps_i[start][0], data, count * 4u * sizeof(int32_t));
    g_ktgl.consts.ps_aux_dirty = 1u;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_const_set_vs_b(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    for (uint32_t i = 0; i < count && (start + i) < 16u; ++i) {
        const uint32_t bit = 1u << (start + i);
        if (data[i]) g_ktgl.consts.vs_bool_mask |= bit;
        else g_ktgl.consts.vs_bool_mask &= ~bit;
    }
    g_ktgl.consts.vs_aux_dirty = 1u;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_const_set_ps_b(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    for (uint32_t i = 0; i < count && (start + i) < 16u; ++i) {
        const uint32_t bit = 1u << (start + i);
        if (data[i]) g_ktgl.consts.ps_bool_mask |= bit;
        else g_ktgl.consts.ps_bool_mask &= ~bit;
    }
    g_ktgl.consts.ps_aux_dirty = 1u;
    g_ktgl.stats.const_raw_calls++;
}

void dw8_ktgl_reset_constants(void) {
    uint32_t next_vs_gen = g_ktgl.consts.vs_generation + 1u;
    uint32_t next_ps_gen = g_ktgl.consts.ps_generation + 1u;
    std::memset(&g_ktgl.consts, 0, sizeof(g_ktgl.consts));
    g_ktgl.consts.vs_generation = next_vs_gen ? next_vs_gen : 1u;
    g_ktgl.consts.ps_generation = next_ps_gen ? next_ps_gen : 1u;
    g_ktgl.consts.vs_aux_dirty  = 1u;
    g_ktgl.consts.ps_aux_dirty  = 1u;
}

const dw8_ktgl_const_state_t *dw8_ktgl_get_const_state(void) {
    return &g_ktgl.consts;
}

int dw8_ktgl_coalesce_dirty_constants(uint32_t *out_vs_min, uint32_t *out_vs_count,
                                      uint32_t *out_ps_min, uint32_t *out_ps_count) {
    int mask = 0;
    if (out_vs_min) *out_vs_min = 0u;
    if (out_vs_count) *out_vs_count = 0u;
    if (out_ps_min) *out_ps_min = 0u;
    if (out_ps_count) *out_ps_count = 0u;

    if (g_ktgl.consts.vs_dirty_any) {
        if (out_vs_min) *out_vs_min = g_ktgl.consts.dirty_vs_min;
        if (out_vs_count) *out_vs_count = g_ktgl.consts.dirty_vs_max - g_ktgl.consts.dirty_vs_min;
        std::memset(g_ktgl.consts.dirty_vs_f, 0, sizeof(g_ktgl.consts.dirty_vs_f));
        g_ktgl.consts.dirty_vs_min = 0u;
        g_ktgl.consts.dirty_vs_max = 0u;
        g_ktgl.consts.vs_dirty_any = 0u;
        mask |= 1;
    }
    if (g_ktgl.consts.ps_dirty_any) {
        if (out_ps_min) *out_ps_min = g_ktgl.consts.dirty_ps_min;
        if (out_ps_count) *out_ps_count = g_ktgl.consts.dirty_ps_max - g_ktgl.consts.dirty_ps_min;
        std::memset(g_ktgl.consts.dirty_ps_f, 0, sizeof(g_ktgl.consts.dirty_ps_f));
        g_ktgl.consts.dirty_ps_min = 0u;
        g_ktgl.consts.dirty_ps_max = 0u;
        g_ktgl.consts.ps_dirty_any = 0u;
        mask |= 2;
    }
    if (g_ktgl.consts.vs_aux_dirty || g_ktgl.consts.ps_aux_dirty) {
        g_ktgl.consts.vs_aux_dirty = 0u;
        g_ktgl.consts.ps_aux_dirty = 0u;
        mask |= 4;
    }
    if (mask != 0) {
        g_ktgl.stats.const_coalesced_flushes++;
    }
    return mask;
}

void dw8_ktgl_get_stats(dw8_ktgl_frame_stats_t *out_stats) {
    if (out_stats) *out_stats = g_ktgl.stats;
}

size_t dw8_ktgl_get_hook_descs(dw8_ktgl_hook_desc_t *out_descs, size_t max_descs) {
    if (!out_descs || max_descs == 0u) return g_ktgl.desc_count;
    size_t n = g_ktgl.desc_count < max_descs ? g_ktgl.desc_count : max_descs;
    std::memcpy(out_descs, g_ktgl.descs, n * sizeof(dw8_ktgl_hook_desc_t));
    return g_ktgl.desc_count;
}

} /* extern "C" */
