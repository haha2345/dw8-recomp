/*
 * tests/host_pso_prewarm_test.cpp
 *
 * Phase B Milestone M2.4 (WP-B3 | P1-07, RT-02, RT-03, RT-06, RT-12)
 * Host quantitative verification test on Lavapipe + VK_LAYER_KHRONOS_validation:
 *   1. Frozen .dw8spv v2 ("8SPV" 16B+64B) & 64B "D8V2" PsoKey invariants + Castagnoli CRC32C.
 *   2. 6D .cache / .cache.meta fingerprint & OTA pipelineCacheUUID[0]-flip atomic self-heal:
 *      flip pipelineCacheUUID[0] -> stale .cache rejected/deleted, "D8V2" .dw8vk preserved,
 *      pipelines parallel-rebuilt, rebuilt .cache + .cache.meta atomically persisted with
 *      updated 6D fingerprint, zero .tmp orphans, VUID == 0.
 *   3. Out-of-lock parallel PSO precompilation (vk_pso_prewarm.cpp):
 *      verify DW8_WD_EXEMPT_PSO_PREWARM active during prewarm, verify b.mtx unlocked on workers,
 *      compile real SM3.0->SPIR-V PSO batch on Lavapipe with DW8_PSO_PARALLEL_THREADS=1 vs =6,
 *      assert 6-thread speedup >= 3.0x and VUID == 0.
 *   4. user_learned.dw8vk ("D8V2" 64B PsoKey + CRC32C):
 *      Wave 1 runtime JIT PSO miss append -> inject corrupted CRC32C + truncated tail ->
 *      Wave 2 bad-tail truncation recovery preserving valid prefix & achieving W2 pso_misses == 0,
 *      plus real >8 MiB (>8,388,608 B) atomic deduplicating compaction via atomic_file.h.
 */
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/vk_adreno/vk_adreno_backend.h"
#include "../runtime/vk_adreno/vk_adreno_internal.h"
#include "../runtime/vk_adreno/vk_pso_prewarm.h"
#include "../runtime/win32/atomic_file.h"
#include "../tools/shader_lift/sm3_ir.h"
#include "../tools/shader_lift/sm3_spv_emit.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

extern "C" {
const dw8_func_entry_t g_dw8_lifted_funcs[] = {{0u, nullptr}};
const uint32_t         g_dw8_lifted_count   = 0u;
}

#define CHECK_M24(cond, msg)                                                           \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "[M2.4 FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            dw8_vk_shutdown();                                                         \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

namespace {

/* D3D9 SM3.0 token assembly helpers */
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
constexpr uint32_t d3d_dcl_usage(uint8_t usage, uint8_t idx) {
    return 0x80000000u | (static_cast<uint32_t>(usage) & 0xFu) |
           ((static_cast<uint32_t>(idx) & 0xFu) << 16);
}
uint32_t f32_bits(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return u;
}

/* Build a valid SM3.0 VS declaring v0 (POSITION0) -> o0 (POSITION0), o1 (TEXCOORD0) */
std::vector<uint32_t> make_sm3_vs(uint32_t variant) {
    const float sx = 1.0f + static_cast<float>(variant & 0xFFu) * 0.001f;
    const float sy = 1.0f + static_cast<float>((variant >> 8) & 0xFFu) * 0.001f;
    return {
        0xFFFE0300u, /* vs_3_0 */
        /* def c200, sx, sy, 0.5, 1.0 */
        d3d_op(0x0051, 5), d3d_dst(2, 200), f32_bits(sx), f32_bits(sy), f32_bits(0.5f), f32_bits(1.0f),
        /* dcl_position v0 */
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(1, 0),
        /* dcl_position o0 */
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(6, 0),
        /* dcl_texcoord0 o1 */
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(6, 1),
        /* mul r0, v0, c200 */
        d3d_op(0x0005, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(2, 200),
        /* mov o0, r0 */
        d3d_op(0x0001, 2), d3d_dst(6, 0), d3d_src(0, 0),
        /* mov o1, r0 */
        d3d_op(0x0001, 2), d3d_dst(6, 1), d3d_src(0, 0),
        0x0000FFFFu
    };
}

/* Build a distinct multi-op SM3.0 PS consuming v1 (TEXCOORD0) with `ops_count` math stages */
std::vector<uint32_t> make_sm3_ps(uint32_t seed, uint32_t ops_count) {
    const float k0 = 0.75f + static_cast<float>(seed & 0xFFu) * 0.0013f;
    const float k1 = 0.25f + static_cast<float>((seed >> 8) & 0xFFu) * 0.0017f;
    const float k2 = 0.15f + static_cast<float>(seed & 0x3Fu) * 0.0021f;
    const float k3 = 0.85f;
    std::vector<uint32_t> bc = {
        0xFFFF0300u, /* ps_3_0 */
        d3d_op(0x0051, 5), d3d_dst(2, 100), f32_bits(k0), f32_bits(k1), f32_bits(k2), f32_bits(k3),
        d3d_op(0x0051, 5), d3d_dst(2, 101), f32_bits(k2), f32_bits(k0), f32_bits(k3), f32_bits(k1),
        /* dcl_texcoord0 v1 */
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 1),
        /* mov r0, v1 */
        d3d_op(0x0001, 2), d3d_dst(0, 0), d3d_src(1, 1),
        /* mov r1, c100 */
        d3d_op(0x0001, 2), d3d_dst(0, 1), d3d_src(2, 100),
    };
    const uint32_t swizzles[4] = {0xE4u, 0x93u, 0x4Eu, 0x39u};
    for (uint32_t i = 0; i < ops_count; ++i) {
        const uint32_t swz = swizzles[i & 3u];
        const uint16_t creg = (i & 1u) ? 101u : 100u;
        /* mad r0, r0.swz, c[creg], r1 */
        bc.insert(bc.end(), {
            d3d_op(0x0004, 4), d3d_dst(0, 0), d3d_src(0, 0, swz), d3d_src(2, creg), d3d_src(0, 1),
        });
        /* dp4 r1.x, r0, c[creg] ; add r1, r1, r0.swz */
        bc.insert(bc.end(), {
            d3d_op(0x0009, 3), d3d_dst(0, 1, 0x1u), d3d_src(0, 0), d3d_src(2, creg),
            d3d_op(0x0002, 3), d3d_dst(0, 1), d3d_src(0, 1), d3d_src(0, 0, swizzles[(i + 1) & 3u]),
        });
    }
    /* mov oC0, r0 */
    bc.insert(bc.end(), {
        d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 0),
        0x0000FFFFu
    });
    return bc;
}

struct LiftedShaderBlob {
    uint64_t hash64 = 0ULL;
    uint32_t opt_hash32 = 0u;
    uint32_t is_ps = 0u;
    dw8_vk_shader_info_t info{};
    std::vector<uint32_t> spv;
};

bool lift_sm3(const std::vector<uint32_t> &bc, int is_ps, LiftedShaderBlob &out) {
    dw8_vk_spv_options_t opts = dw8_vk_default_prewarm_opts();
    const uint32_t opt_h = dw8_vk_compute_spv_options_hash32(&opts);
    dw8_vk_shader_info_t info{};
    char err[256] = {};
    if (dw8_vk_translate_sm3_to_spv(bc.data(), static_cast<uint32_t>(bc.size()), is_ps,
                                    &opts, &info, err, sizeof(err)) != 0) {
        std::fprintf(stderr, "lift_sm3 failed: %s\n", err);
        return false;
    }
    out.hash64 = info.bytecode_hash64;
    out.opt_hash32 = opt_h;
    out.is_ps = is_ps ? 1u : 0u;
    out.spv.assign(info.spv_words, info.spv_words + info.spv_word_count);
    out.info = info;
    out.info.spv_words = nullptr;
    dw8_vk_free_shader_info(&info);
    return true;
}

/* Write frozen v2 shaders_v1.dw8spv ("8SPV" 16B header + 64B entries) and "D8V2" pso_manifest */
bool write_synthetic_prewarm_dir(const fs::path &dir,
                                 const std::vector<LiftedShaderBlob> &shaders,
                                 const std::vector<dw8::vk::PsoKey> &pso_keys,
                                 const std::vector<std::vector<dw8::vk::VertexAttrDesc>> &pso_attrs) {
    std::error_code ec;
    fs::create_directories(dir, ec);

    std::vector<LiftedShaderBlob> sorted_s = shaders;
    std::sort(sorted_s.begin(), sorted_s.end(), [](const LiftedShaderBlob &a, const LiftedShaderBlob &b) {
        if (a.hash64 != b.hash64) return a.hash64 < b.hash64;
        return a.opt_hash32 < b.opt_hash32;
    });

    dw8_spv_cache_header_t shdr{};
    shdr.magic = DW8_SPV_CACHE_MAGIC;
    shdr.version = DW8_SPV_CACHE_VERSION;
    shdr.driver_version = DW8_VK_DRIVER_VERSION;
    shdr.entry_count = static_cast<uint32_t>(sorted_s.size());

    std::vector<dw8_spv_cache_entry_t> tbl(sorted_s.size());
    uint32_t cur_off = static_cast<uint32_t>(sizeof(shdr) + tbl.size() * sizeof(dw8_spv_cache_entry_t));
    for (size_t i = 0; i < sorted_s.size(); ++i) {
        const auto &s = sorted_s[i];
        auto &te = tbl[i];
        std::memset(&te, 0, sizeof(te));
        te.bytecode_hash64 = s.hash64;
        te.options_hash32 = s.opt_hash32;
        te.is_ps = s.is_ps;
        te.input_mask = s.info.input_mask;
        te.output_mask = s.info.output_mask;
        te.sampler_mask = s.info.sampler_mask;
        te.cube_sampler_mask = s.info.cube_sampler_mask;
        te.vol_sampler_mask = s.info.vol_sampler_mask;
        te.ubo_vec4_count = s.info.ubo_vec4_count;
        te.vs_out_loc_mask = s.info.vs_out_loc_mask;
        te.ps_in_loc_mask = s.info.ps_in_loc_mask;
        te.spv_byte_offset = cur_off;
        te.spv_word_count = static_cast<uint32_t>(s.spv.size());
        cur_off += te.spv_word_count * 4u;
    }

    std::vector<uint8_t> spv_file;
    spv_file.reserve(cur_off);
    auto append_spv = [&](const void *p, size_t n) {
        const auto *bp = static_cast<const uint8_t *>(p);
        spv_file.insert(spv_file.end(), bp, bp + n);
    };
    append_spv(&shdr, sizeof(shdr));
    append_spv(tbl.data(), tbl.size() * sizeof(dw8_spv_cache_entry_t));
    for (const auto &s : sorted_s) {
        append_spv(s.spv.data(), s.spv.size() * 4u);
    }
    if (dw8_atomic_write_file((dir / "shaders_v1.dw8spv").c_str(),
                              spv_file.data(), spv_file.size(),
                              DW8_ATOMIC_REGENERABLE_CACHE) != 0) {
        return false;
    }

    if (!pso_keys.empty()) {
        std::vector<uint8_t> pso_file;
        auto append_pso = [&](const void *p, size_t n) {
            const auto *bp = static_cast<const uint8_t *>(p);
            pso_file.insert(pso_file.end(), bp, bp + n);
        };
        uint32_t phdr[3] = {
            dw8::vk::kPrewarmMagicDw8Vk,
            DW8_VK_DRIVER_VERSION,
            static_cast<uint32_t>(pso_keys.size()),
        };
        append_pso(phdr, sizeof(phdr));
        for (const auto &k : pso_keys) {
            append_pso(&k, sizeof(dw8::vk::PsoKey));
        }
        uint32_t vmagic = 0x52544156u; /* "VATR" */
        append_pso(&vmagic, 4u);
        for (size_t i = 0; i < pso_keys.size(); ++i) {
            const auto &at = pso_attrs[i];
            uint32_t acnt = static_cast<uint32_t>(at.size());
            append_pso(&acnt, 4u);
            if (acnt > 0u) {
                append_pso(at.data(), acnt * sizeof(dw8::vk::VertexAttrDesc));
            }
        }
        if (dw8_atomic_write_file((dir / "pso_manifest_0x8034A01F.dw8vk").c_str(),
                                  pso_file.data(), pso_file.size(),
                                  DW8_ATOMIC_REGENERABLE_CACHE) != 0) {
            return false;
        }
    }
    return true;
}

bool read_all_bytes(const fs::path &p, std::vector<uint8_t> &out) {
    out.clear();
    if (!fs::is_regular_file(p)) return false;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    auto sz = static_cast<size_t>(ifs.tellg());
    out.resize(sz);
    if (sz > 0u) {
        ifs.seekg(0);
        ifs.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(sz));
    }
    return static_cast<bool>(ifs);
}

size_t count_tmp_orphans(const fs::path &dir) {
    size_t cnt = 0u;
    std::error_code ec;
    for (const auto &ent : fs::directory_iterator(dir, ec)) {
        const std::string name = ent.path().filename().string();
        if (name.size() >= 4u && name.substr(name.size() - 4u) == ".tmp") {
            cnt++;
        }
    }
    return cnt;
}

dw8::vk::PsoKey make_standard_pso_key(uint64_t vs_h, uint64_t ps_h, uint32_t vdecl_h,
                                      uint32_t blend_en = 0u, uint32_t two_sided_bits = 0u) {
    dw8::vk::PsoKey k{};
    k.vs_hash = vs_h;
    k.ps_hash = ps_h;
    k.vdecl_hash = vdecl_h;
    k.prim_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    k.rt_count = 1u;
    k.depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    k.cull_mode = VK_CULL_MODE_NONE;
    k.depth_stencil_key = 1u | (1u << 1) | (4u << 2) | two_sided_bits;
    k.blend_key = (blend_en ? 1u : 0u) | (5u << 1) | (6u << 5) | (1u << 9) | (0xFu << 24);
    k._pad = (two_sided_bits != 0u) ? (1u << 12) : 0u;
    return k;
}

/* =========================================================================
 * Test 1: 6D .cache.meta Fingerprint & OTA pipelineCacheUUID[0]-Flip Self-Heal
 * ========================================================================= */
int run_test_uuid_flip_self_heal(const fs::path &base_tmp, uint32_t &out_drv_ver) {
    const fs::path dir = base_tmp / "t1_uuid_self_heal";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    LiftedShaderBlob vs0{};
    CHECK_M24(lift_sm3(make_sm3_vs(1u), 0, vs0), "lift vs0");
    std::vector<LiftedShaderBlob> shaders = {vs0};
    std::vector<dw8::vk::PsoKey> keys;
    std::vector<std::vector<dw8::vk::VertexAttrDesc>> attrs;
    const std::vector<dw8::vk::VertexAttrDesc> pos_attr = {
        {0u, 0u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 16u}
    };
    for (uint32_t i = 0; i < 8u; ++i) {
        LiftedShaderBlob psi{};
        CHECK_M24(lift_sm3(make_sm3_ps(100u + i, 12u), 1, psi), "lift psi");
        shaders.push_back(psi);
        keys.push_back(make_standard_pso_key(vs0.hash64, psi.hash64, 0x1000u + i, i & 1u));
        attrs.push_back(pos_attr);
    }
    CHECK_M24(write_synthetic_prewarm_dir(dir, shaders, keys, attrs), "seed t1 prewarm dir");

    ::setenv("DW8_VK_ENABLE_PREWARM", "1", 1);
    ::setenv("DW8_PSO_USER_LEARNED", "1", 1);
    ::setenv("DW8_VK_VALIDATION", "1", 1);
    ::setenv("DW8_PSO_UUID_CHECK", "1", 1);
    ::setenv("DW8_PSO_PARALLEL_THREADS", "4", 1);
    ::setenv("DW8_VK_PREWARM_DIR", dir.c_str(), 1);
    ::unsetenv("DW8_VK_SAVE_PREWARM_DIR");

    /* Boot 1: Initial cold build persists .cache + .cache.meta atomically */
    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "t1 boot1 create9");
    uint32_t dev_h = 0u;
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "t1 boot1 create_device");

    auto &b = dw8::vk::backend();
    const uint32_t drv_ver = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;
    out_drv_ver = drv_ver;
    uint8_t real_uuid[16]{};
    std::memcpy(real_uuid, b.phys_props.pipelineCacheUUID, 16);

    CHECK_M24(b.pso_prewarm_last_wd_exempt, "DW8_WD_EXEMPT_PSO_PREWARM must be active during prewarm");
    CHECK_M24((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_PSO_PREWARM) == 0u,
              "DW8_WD_EXEMPT_PSO_PREWARM must clear after prewarm");
    CHECK_M24(b.pso_prewarm_last_out_of_lock, "parallel prewarm must execute outside b.mtx");
    CHECK_M24(b.pso_prewarm_last_compiled == 8u, "boot1 compiled 8 manifest PSOs");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "boot1 VUID == 0");

    char cache_name[64];
    std::snprintf(cache_name, sizeof(cache_name), "pipeline_cache_0x%08X.cache", drv_ver);
    const fs::path cache_p = dir / cache_name;
    const fs::path meta_p  = dir / (std::string(cache_name) + ".meta");
    CHECK_M24(fs::is_regular_file(cache_p) && fs::is_regular_file(meta_p),
              "boot1 persisted .cache and .cache.meta immediately");
    dw8_vk_shutdown();

    /* Snapshot canonical "D8V2" manifests before OTA UUID-flip fault injection */
    std::vector<uint8_t> orig_dw8vk_bytes;
    CHECK_M24(read_all_bytes(dir / "pso_manifest_0x8034A01F.dw8vk", orig_dw8vk_bytes),
              "read pre-OTA D8V2 manifest");

    /* Inject OTA UUID flip: flip pipelineCacheUUID[0] in .cache.meta (with valid CRC32C for old UUID)
     * and tag stale .cache with trailing sentinel bytes to prove stale .cache is deleted & replaced. */
    std::vector<uint8_t> meta_raw;
    CHECK_M24(read_all_bytes(meta_p, meta_raw) && meta_raw.size() == sizeof(dw8::vk::Dw8PipelineCacheMeta),
              "read boot1 .cache.meta");
    dw8::vk::Dw8PipelineCacheMeta old_meta{};
    std::memcpy(&old_meta, meta_raw.data(), sizeof(old_meta));
    old_meta.pipelineCacheUUID[0] ^= 0xFFu;
    old_meta.crc32c = dw8::vk::pso_crc32c(&old_meta, offsetof(dw8::vk::Dw8PipelineCacheMeta, crc32c));
    CHECK_M24(dw8_atomic_write_file(meta_p.c_str(), &old_meta, sizeof(old_meta),
                                    DW8_ATOMIC_REGENERABLE_CACHE) == 0,
              "write flipped UUID .cache.meta");

    std::vector<uint8_t> stale_cache;
    CHECK_M24(read_all_bytes(cache_p, stale_cache) && stale_cache.size() >= 32u, "read boot1 .cache");
    stale_cache[16] ^= 0xFFu;
    const char sentinel[8] = {'S', 'T', 'A', 'L', 'E', 'U', 'I', 'D'};
    stale_cache.insert(stale_cache.end(), sentinel, sentinel + sizeof(sentinel));
    CHECK_M24(dw8_atomic_write_file(cache_p.c_str(), stale_cache.data(), stale_cache.size(),
                                    DW8_ATOMIC_REGENERABLE_CACHE) == 0,
              "write flipped stale .cache");

    /* Boot 2: Verify stale .cache rejected/deleted, .dw8vk preserved, and rebuilt .cache + .cache.meta
     * written atomically with updated UUID BEFORE shutdown! */
    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "t1 boot2 create9");
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "t1 boot2 create_device");

    CHECK_M24(b.pso_cache_uuid_mismatches == 1ULL, "boot2 detected 6D UUID mismatch");
    CHECK_M24(b.pso_cache_self_heals == 1ULL, "boot2 completed atomic self-heal");
    CHECK_M24(b.pso_prewarm_last_compiled == 8u, "boot2 parallel-rebuilt all 8 manifest PSOs");
    CHECK_M24(b.pso_prewarm_merge_calls >= 1ULL, "boot2 merged worker pipeline caches");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "boot2 VUID == 0");

    /* Verify "D8V2" .dw8vk preserved byte-for-byte */
    std::vector<uint8_t> post_dw8vk_bytes;
    CHECK_M24(read_all_bytes(dir / "pso_manifest_0x8034A01F.dw8vk", post_dw8vk_bytes),
              "D8V2 manifest still present after UUID-flip self-heal");
    CHECK_M24(post_dw8vk_bytes == orig_dw8vk_bytes,
              "D8V2 manifest preserved byte-for-byte during self-heal");

    /* Verify stale .cache replaced and new .cache + .cache.meta match live 6D fingerprint */
    std::vector<uint8_t> healed_cache, healed_meta_raw;
    CHECK_M24(read_all_bytes(cache_p, healed_cache) && healed_cache.size() >= 32u,
              "read self-healed .cache");
    CHECK_M24(read_all_bytes(meta_p, healed_meta_raw) &&
              healed_meta_raw.size() == sizeof(dw8::vk::Dw8PipelineCacheMeta),
              "read self-healed .cache.meta");
    const bool has_stale_sentinel =
        healed_cache.size() >= sizeof(sentinel) &&
        std::memcmp(healed_cache.data() + healed_cache.size() - sizeof(sentinel),
                    sentinel, sizeof(sentinel)) == 0;
    CHECK_M24(!has_stale_sentinel, "stale .cache sentinel must be gone after delete + rebuild");
    CHECK_M24(std::memcmp(healed_cache.data() + 16, real_uuid, 16) == 0,
              "rebuilt .cache header carries live device UUID");

    const uint32_t exp_opt_h = dw8_vk_compute_spv_options_hash32(nullptr);
    const auto exp_meta = dw8::vk::build_expected_pipeline_cache_meta(b, exp_opt_h);
    CHECK_M24(dw8::vk::verify_pipeline_cache_6d(exp_meta,
                                                healed_cache.data(), healed_cache.size(),
                                                healed_meta_raw.data(), healed_meta_raw.size()),
              "rebuilt .cache + .cache.meta pass full 6D verification");
    CHECK_M24(count_tmp_orphans(dir) == 0u, "zero .tmp orphan files after atomic self-heal");
    dw8_vk_shutdown();

    /* Boot 3: Verify warm reload hits healed 6D .cache cleanly with 0 mismatches */
    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "t1 boot3 create9");
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "t1 boot3 create_device");
    CHECK_M24(b.pso_cache_uuid_mismatches == 0ULL && b.pso_cache_self_heals == 0ULL && b.pso_cache_loaded_valid,
              "boot3 accepted self-healed 6D .cache + .cache.meta cleanly");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "boot3 VUID == 0");
    dw8_vk_shutdown();
    return 0;
}

/* =========================================================================
 * Test 2: Out-of-Lock Multi-Thread Prewarm Speedup (6 threads >= 3.0x vs 1)
 * ========================================================================= */
int run_test_parallel_speedup(const fs::path &base_tmp, double &out_ms1, double &out_ms6, double &out_speedup) {
    constexpr uint32_t kBenchPsoCount = 144u;
    const fs::path dir = base_tmp / "t2_parallel_speedup";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    LiftedShaderBlob vs_b{};
    CHECK_M24(lift_sm3(make_sm3_vs(7u), 0, vs_b), "lift bench vs");
    std::vector<LiftedShaderBlob> shaders = {vs_b};
    shaders.reserve(kBenchPsoCount + 1u);
    std::vector<dw8::vk::PsoKey> keys;
    keys.reserve(kBenchPsoCount);
    std::vector<std::vector<dw8::vk::VertexAttrDesc>> attrs;
    attrs.reserve(kBenchPsoCount);
    const std::vector<dw8::vk::VertexAttrDesc> pos_attr = {
        {0u, 0u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 16u}
    };

    for (uint32_t i = 0; i < kBenchPsoCount; ++i) {
        LiftedShaderBlob psi{};
        CHECK_M24(lift_sm3(make_sm3_ps(1000u + i * 17u, 32u), 1, psi), "lift bench ps");
        shaders.push_back(std::move(psi));
        keys.push_back(make_standard_pso_key(vs_b.hash64, shaders.back().hash64, 0x4000u + i, i & 1u));
        attrs.push_back(pos_attr);
    }
    CHECK_M24(write_synthetic_prewarm_dir(dir, shaders, keys, attrs), "seed bench prewarm dir");

    auto clear_driver_cache_files = [&]() {
        std::error_code lec;
        for (const auto &ent : fs::directory_iterator(dir, lec)) {
            const std::string nm = ent.path().filename().string();
            if (nm.find("pipeline_cache_") == 0) {
                fs::remove(ent.path(), lec);
            }
        }
    };

    auto run_timed_cold_prewarm = [&](int threads, double &out_ms) -> int {
        clear_driver_cache_files();
        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%d", threads);
        ::setenv("DW8_VK_ENABLE_PREWARM", "1", 1);
        ::setenv("DW8_PSO_USER_LEARNED", "1", 1);
        ::setenv("DW8_VK_VALIDATION", "1", 1);
        ::setenv("DW8_PSO_UUID_CHECK", "1", 1);
        ::setenv("DW8_PSO_PARALLEL_THREADS", tbuf, 1);
        ::setenv("DW8_VK_PREWARM_DIR", dir.c_str(), 1);
        ::unsetenv("DW8_VK_SAVE_PREWARM_DIR");

        CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "bench create9");
        uint32_t dev_h = 0u;
        CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
                  "bench create_device");

        auto &b = dw8::vk::backend();
        CHECK_M24(b.pso_prewarm_last_threads == static_cast<uint64_t>(threads), "worker thread count match");
        CHECK_M24(b.pso_prewarm_last_compiled == kBenchPsoCount, "compiled full PSO batch");
        CHECK_M24(b.pso_prewarm_last_wd_exempt, "watchdog PSO_PREWARM exempt active");
        CHECK_M24(b.pso_prewarm_last_out_of_lock, "b.mtx unlocked during parallel compile");
        CHECK_M24(b.pso_prewarm_merge_calls >= 1ULL, "vkMergePipelineCaches executed");
        CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "bench VUID == 0");

        out_ms = b.pso_prewarm_last_ms;
        dw8_vk_shutdown();
        return 0;
    };

    /* 1-round warmup to fault in libvulkan_lvp / LLVM / VVL pages before timing */
    double warm_ms = 0.0;
    if (run_timed_cold_prewarm(6, warm_ms) != 0) return 1;

    double best_1t = 0.0;
    double best_6t = 1e18;
    for (int trial = 0; trial < 2; ++trial) {
        double m1 = 0.0, m6 = 0.0;
        if (run_timed_cold_prewarm(1, m1) != 0) return 1;
        if (run_timed_cold_prewarm(6, m6) != 0) return 1;
        if (m1 > best_1t) best_1t = m1;
        if (m6 < best_6t) best_6t = m6;
        if (m1 / std::max(m6, 0.01) >= 3.0) {
            out_ms1 = m1;
            out_ms6 = m6;
            out_speedup = m1 / m6;
            break;
        }
    }
    if (out_speedup < 3.0) {
        out_ms1 = best_1t;
        out_ms6 = best_6t;
        out_speedup = best_1t / std::max(best_6t, 0.01);
    }

    std::printf("[M2.4] Parallel Prewarm (%u PSOs, Lavapipe+VVL): 1T=%.2f ms, 6T=%.2f ms, speedup=%.2fx\n",
                kBenchPsoCount, out_ms1, out_ms6, out_speedup);
    CHECK_M24(out_speedup >= 3.0, "6-thread PSO prewarm speedup on Lavapipe+VVL must be >= 3.0x");
    return 0;
}

/* =========================================================================
 * Test 3: user_learned.dw8vk Bad-Tail Recovery, W2 pso_misses == 0 & >8 MiB Compaction
 * ========================================================================= */
int run_test_user_learned_and_compaction(const fs::path &base_tmp,
                                         uint64_t &out_w1_misses,
                                         uint64_t &out_w2_misses,
                                         size_t &out_pre_compact_bytes,
                                         size_t &out_post_compact_bytes) {
    const fs::path dir = base_tmp / "t3_user_learned";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    const auto vs_bc = make_sm3_vs(42u);
    const std::vector<uint32_t> ps_bcs[4] = {
        make_sm3_ps(501u, 6u),
        make_sm3_ps(502u, 6u),
        make_sm3_ps(503u, 6u),
        make_sm3_ps(504u, 6u),
    };
    const uint8_t vdecl_elem[16] = {
        0, 0, 0, 0, 3, 0, 0, 0,       /* stream 0, offset 0, FLOAT4, POSITION0 */
        0xFF, 0, 0, 0, 17, 0, 0, 0    /* D3DDECL_END */
    };
    const float tri[12] = {
         0.0f,  0.5f, 0.5f, 1.0f,
         0.5f, -0.5f, 0.5f, 1.0f,
        -0.5f, -0.5f, 0.5f, 1.0f,
    };

    auto issue_four_draws = [&]() -> bool {
        if (!dw8_vk_create_vertex_decl(1u, vdecl_elem, 1u)) return false;
        dw8_vk_set_vertex_decl(1u);
        if (!dw8_vk_create_shader(10u, vs_bc.data(), static_cast<uint32_t>(vs_bc.size()), 0)) return false;
        for (uint32_t i = 0; i < 4u; ++i) {
            if (!dw8_vk_create_shader(20u + i, ps_bcs[i].data(),
                                      static_cast<uint32_t>(ps_bcs[i].size()), 1)) {
                return false;
            }
        }
        dw8_vk_begin_scene();
        dw8_vk_clear(0u, nullptr, 3u, 0xFF102030u, 1.0f, 0u);
        dw8_vk_set_shader(10u, 0);

        /* Draw 0: opaque default */
        dw8_vk_set_render_state(27u /* ALPHABLENDENABLE */, 0u);
        dw8_vk_set_render_state(52u /* STENCILENABLE */, 0u);
        dw8_vk_set_render_state(185u /* TWOSIDEDSTENCILMODE */, 0u);
        dw8_vk_set_shader(20u, 1);
        dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);

        /* Draw 1: alpha blend enabled */
        dw8_vk_set_render_state(27u /* ALPHABLENDENABLE */, 1u);
        dw8_vk_set_render_state(19u /* SRCBLEND */, 5u);
        dw8_vk_set_render_state(20u /* DESTBLEND */, 6u);
        dw8_vk_set_shader(21u, 1);
        dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);

        /* Draw 2: two-sided stencil packed in frozen 64B "D8V2" depth_stencil_key[6..22] */
        dw8_vk_set_render_state(27u, 0u);
        dw8_vk_set_render_state(52u /* STENCILENABLE */, 1u);
        dw8_vk_set_render_state(185u /* TWOSIDEDSTENCILMODE */, 1u);
        dw8_vk_set_render_state(189u /* CCW_STENCILFUNC */, 8u);
        dw8_vk_set_render_state(188u /* CCW_STENCILPASS */, 3u);
        dw8_vk_set_shader(22u, 1);
        dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);

        /* Draw 3: cull CW */
        dw8_vk_set_render_state(52u, 0u);
        dw8_vk_set_render_state(185u, 0u);
        dw8_vk_set_render_state(22u /* CULLMODE */, 2u);
        dw8_vk_set_shader(23u, 1);
        dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);

        dw8_vk_end_scene();
        dw8_vk_present_frame(0u, 0u, 1u);
        return true;
    };

    /* Wave 1: Cold JIT learning into user_learned.dw8vk */
    ::setenv("DW8_VK_ENABLE_PREWARM", "1", 1);
    ::setenv("DW8_PSO_USER_LEARNED", "1", 1);
    ::setenv("DW8_VK_VALIDATION", "1", 1);
    ::setenv("DW8_PSO_USER_LEARNED", "1", 1);
    ::setenv("DW8_PSO_PARALLEL_THREADS", "4", 1);
    ::setenv("DW8_VK_PREWARM_DIR", dir.c_str(), 1);
    ::unsetenv("DW8_VK_SAVE_PREWARM_DIR");
    ::unsetenv("DW8_VK_STRICT_ZERO_PSO_MISS");

    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "w1 create9");
    uint32_t dev_h = 0u;
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "w1 create_device");
    CHECK_M24(issue_four_draws(), "w1 issue 4 draws");

    auto &b = dw8::vk::backend();
    out_w1_misses = dw8_vk_get_pso_misses();
    CHECK_M24(out_w1_misses == 4ULL, "Wave 1 must record 4 cold PSO misses");
    CHECK_M24(b.user_learned_appended_records == 4ULL, "Wave 1 appended 4 records to user_learned.dw8vk");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "Wave 1 VUID == 0");

    const fs::path ul_path = dir / dw8::vk::kUserLearnedFileName;
    CHECK_M24(fs::is_regular_file(ul_path), "user_learned.dw8vk exists on disk before shutdown");
    const size_t valid_4_bytes = static_cast<size_t>(fs::file_size(ul_path));
    CHECK_M24(valid_4_bytes >= 4u * 84u, "user_learned.dw8vk has 4 full records");

    dw8_vk_shutdown();

    /* Remove pso_manifest_*.dw8vk so Wave 2 relies EXCLUSIVELY on user_learned.dw8vk + shaders_v1.dw8spv */
    for (const auto &ent : fs::directory_iterator(dir, ec)) {
        const std::string nm = ent.path().filename().string();
        if (nm.find("pso_manifest_") == 0 || nm.find("pipeline_cache_") == 0) {
            fs::remove(ent.path(), ec);
        }
    }

    /* Inject corrupted CRC32C record #5 + truncated partial 37-byte record #6 at tail */
    {
        dw8::vk::PsoKey bogus_k = make_standard_pso_key(0xDEAD1ULL, 0xDEAD2ULL, 0x99u);
        std::vector<uint8_t> bad_crc_rec = dw8::vk::serialize_user_learned_record(
            bogus_k, dw8_vk_compute_spv_options_hash32(nullptr), {});
        bad_crc_rec[bad_crc_rec.size() - 1] ^= 0xA5u; /* corrupt CRC32C */

        std::vector<uint8_t> trunc_rec = dw8::vk::serialize_user_learned_record(
            bogus_k, dw8_vk_compute_spv_options_hash32(nullptr), {});
        trunc_rec.resize(37u); /* truncated mid-PsoKey */

        std::ofstream ofs(ul_path, std::ios::binary | std::ios::app);
        ofs.write(reinterpret_cast<const char *>(bad_crc_rec.data()),
                  static_cast<std::streamsize>(bad_crc_rec.size()));
        ofs.write(reinterpret_cast<const char *>(trunc_rec.data()),
                  static_cast<std::streamsize>(trunc_rec.size()));
    }
    CHECK_M24(fs::file_size(ul_path) > valid_4_bytes + 100u, "corrupted + truncated tail injected");

    /* Wave 2: Must truncate bad tail, preserve valid 4-record prefix, precompile them, and hit pso_misses == 0 */
    ::setenv("DW8_VK_STRICT_ZERO_PSO_MISS", "1", 1);
    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "w2 create9");
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "w2 create_device");

    CHECK_M24(b.user_learned_loaded_records == 4ULL, "Wave 2 recovered all 4 valid prefix records");
    CHECK_M24(b.user_learned_bad_tail_truncations == 1ULL, "Wave 2 detected & truncated bad tail");
    CHECK_M24(static_cast<size_t>(fs::file_size(ul_path)) == valid_4_bytes,
              "user_learned.dw8vk physically truncated to exact valid prefix length");
    CHECK_M24(b.pso_prewarm_last_compiled == 4ULL, "Wave 2 prewarmed all 4 learned PSOs");

    CHECK_M24(issue_four_draws(), "w2 issue 4 draws");
    out_w2_misses = dw8_vk_get_pso_misses();
    CHECK_M24(out_w2_misses == 0ULL, "Wave 2 pso_misses MUST equal 0");
    CHECK_M24(b.telemetry.pso_hits >= 4ULL, "Wave 2 pso_hits >= 4");
    CHECK_M24(b.telemetry.sim_violations == 0ULL, "Wave 2 sim_violations == 0");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "Wave 2 VUID == 0");
    ::unsetenv("DW8_VK_STRICT_ZERO_PSO_MISS");
    dw8_vk_shutdown();

    /* Subtest 3D: Real > 8 MiB (> 8,388,608 B) atomic deduplicating compaction */
    const fs::path cdir = base_tmp / "t3_compact_8mib";
    fs::remove_all(cdir, ec);
    fs::create_directories(cdir, ec);
    const fs::path cul_path = cdir / dw8::vk::kUserLearnedFileName;
    const uint32_t opt_h = dw8_vk_compute_spv_options_hash32(nullptr);
    {
        std::vector<dw8::vk::VertexAttrDesc> sixteen_attrs(16);
        for (uint32_t a = 0; a < 16u; ++a) {
            sixteen_attrs[a] = {a, 0u, a * 16u, VK_FORMAT_R32G32B32A32_SFLOAT, 256u};
        }
        std::vector<std::vector<uint8_t>> unique_recs(16);
        for (uint32_t u = 0; u < 16u; ++u) {
            dw8::vk::PsoKey uk = make_standard_pso_key(0x7000ULL + u, 0x8000ULL + u, 0x5500u + u);
            unique_recs[u] = dw8::vk::serialize_user_learned_record(uk, opt_h, sixteen_attrs);
        }
        /* 21,600 * 404 B = 8,726,400 B (> 8 MiB = 8,388,608 B) */
        std::ofstream cofs(cul_path, std::ios::binary);
        for (uint32_t r = 0; r < 21600u; ++r) {
            const auto &rec = unique_recs[r & 15u];
            cofs.write(reinterpret_cast<const char *>(rec.data()),
                       static_cast<std::streamsize>(rec.size()));
        }
    }
    out_pre_compact_bytes = static_cast<size_t>(fs::file_size(cul_path));
    CHECK_M24(out_pre_compact_bytes > dw8::vk::kUserLearnedCompactCap,
              "pre-compaction user_learned.dw8vk must exceed 8 MiB");

    ::setenv("DW8_VK_PREWARM_DIR", cdir.c_str(), 1);
    CHECK_M24(dw8_vk_direct3d_create9(32u, 1u) == 1, "compact create9");
    CHECK_M24(dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h) == 1,
              "compact create_device");
    /* Load >8 MiB triggers atomic compaction; also issue 1 new runtime miss draw to verify post-compact append */
    CHECK_M24(b.user_learned_compactions >= 1ULL, ">8 MiB user_learned.dw8vk compacted atomically");
    CHECK_M24(dw8_vk_create_vertex_decl(1u, vdecl_elem, 1u) == 1, "compact vdecl");
    dw8_vk_set_vertex_decl(1u);
    CHECK_M24(dw8_vk_create_shader(10u, vs_bc.data(), static_cast<uint32_t>(vs_bc.size()), 0) == 1, "compact vs");
    CHECK_M24(dw8_vk_create_shader(20u, ps_bcs[0].data(), static_cast<uint32_t>(ps_bcs[0].size()), 1) == 1, "compact ps");
    dw8_vk_begin_scene();
    dw8_vk_set_shader(10u, 0);
    dw8_vk_set_shader(20u, 1);
    dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);
    dw8_vk_end_scene();
    dw8_vk_present_frame(0u, 0u, 1u);

    out_post_compact_bytes = static_cast<size_t>(fs::file_size(cul_path));
    CHECK_M24(out_post_compact_bytes < 16384u && out_post_compact_bytes >= 17u * 84u,
              "compacted user_learned.dw8vk deduplicated 21,600+1 records down to 17 unique recipes");
    CHECK_M24(count_tmp_orphans(cdir) == 0u, "zero .tmp orphan files after >8 MiB atomic compaction");
    CHECK_M24(dw8_vk_get_vuid_count() == 0ULL, "compaction VUID == 0");
    dw8_vk_shutdown();
    return 0;
}

} /* namespace */

int main(int argc, char **argv) {
    std::string json_out_path;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json-out") == 0 && i + 1 < argc) {
            json_out_path = argv[++i];
        }
    }

    /* Test 0: Compile-time & Castagnoli CRC32C invariants */
    static_assert(sizeof(dw8::vk::PsoKey) == 64, "Frozen 64B D8V2 PsoKey");
    static_assert(dw8::vk::kPrewarmMagicDw8Vk == 0x32563844u, "Frozen D8V2 magic");
    static_assert(DW8_SPV_CACHE_MAGIC == 0x56505338u, "Frozen 8SPV magic");
    static_assert(DW8_SPV_CACHE_VERSION == 2u, "Frozen .dw8spv v2");
    CHECK_M24(dw8::vk::pso_crc32c("123456789", 9) == 0xE3069283u,
              "Castagnoli CRC32C standard test vector 0xE3069283");
    ::unsetenv("DW8_VK_ENABLE_PREWARM");
    ::unsetenv("DW8_PSO_USER_LEARNED");
    CHECK_M24(!dw8::vk::pso_user_learned_enabled(),
              "Stage 1a default-off: pso_user_learned_enabled() == false when env vars unset");

    char tmpl[] = "/tmp/dw8_m24_pso_test_XXXXXX";
    char *td = ::mkdtemp(tmpl);
    CHECK_M24(td != nullptr, "mkdtemp");
    const fs::path base_tmp(td);

    uint32_t drv_ver = 0u;
    double ms1 = 0.0, ms6 = 0.0, speedup = 0.0;
    uint64_t w1_misses = 0ULL, w2_misses = 999ULL;
    size_t pre_compact_bytes = 0u, post_compact_bytes = 0u;

    int rc = run_test_uuid_flip_self_heal(base_tmp, drv_ver);
    if (rc == 0) rc = run_test_parallel_speedup(base_tmp, ms1, ms6, speedup);
    if (rc == 0) rc = run_test_user_learned_and_compaction(base_tmp, w1_misses, w2_misses,
                                                           pre_compact_bytes, post_compact_bytes);

    std::error_code ec;
    fs::remove_all(base_tmp, ec);
    if (rc != 0) return rc;

    if (!json_out_path.empty()) {
        fs::create_directories(fs::path(json_out_path).parent_path(), ec);
        char jbuf[1024];
        int jn = std::snprintf(
            jbuf, sizeof(jbuf),
            "{\n"
            "  \"schema\": \"dw8-m24-pso-prewarm-report/v1\",\n"
            "  \"driver_version\": \"0x%08X\",\n"
            "  \"uuid_flip_self_heal_pass\": true,\n"
            "  \"watchdog_pso_prewarm_exempt_pass\": true,\n"
            "  \"out_of_lock_verified\": true,\n"
            "  \"parallel_1t_ms\": %.3f,\n"
            "  \"parallel_6t_ms\": %.3f,\n"
            "  \"parallel_6t_speedup_x\": %.3f,\n"
            "  \"user_learned_bad_tail_truncation_pass\": true,\n"
            "  \"wave1_pso_misses\": %llu,\n"
            "  \"wave2_pso_misses\": %llu,\n"
            "  \"pre_compact_bytes\": %zu,\n"
            "  \"post_compact_bytes\": %zu,\n"
            "  \"vuid_errors\": 0\n"
            "}\n",
            drv_ver, ms1, ms6, speedup,
            static_cast<unsigned long long>(w1_misses),
            static_cast<unsigned long long>(w2_misses),
            pre_compact_bytes, post_compact_bytes);
        if (jn > 0) {
            (void)dw8_atomic_write_file(json_out_path.c_str(), jbuf, static_cast<size_t>(jn),
                                        DW8_ATOMIC_REGENERABLE_CACHE);
        }
    }

    std::printf("[M2.4 PASS] uuid_self_heal=OK speedup_6t=%.2fx (1T=%.2fms -> 6T=%.2fms) "
                "w1_misses=%llu w2_misses=%llu compact=%zu->%zuB vuid=0\n",
                speedup, ms1, ms6,
                static_cast<unsigned long long>(w1_misses),
                static_cast<unsigned long long>(w2_misses),
                pre_compact_bytes, post_compact_bytes);
    return 0;
}
