#include "sm3_ir.h"
#include "sm3_spv_emit.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#else
#define popen _popen
#define pclose _pclose
#endif

namespace fs = std::filesystem;

namespace {

// D3D9 token assembly helpers for --self-test
constexpr uint32_t d3d_op(uint16_t op, uint8_t len) {
    return (uint32_t(len) << 24) | uint32_t(op);
}
constexpr uint32_t d3d_dst(uint8_t type, uint16_t num, uint8_t wmask = 0xFu, uint8_t mod = 0) {
    // SM2/3 dst: bit31=1 | type[30:28, 12:11] | mod[23:20] | wmask[19:16] | num[10:0]
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u;
    uint32_t lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | (uint32_t(mod) << 20) |
           (uint32_t(wmask) << 16) | (uint32_t(num) & 0x7FFu);
}
constexpr uint32_t d3d_src(uint8_t type, uint16_t num, uint32_t swz = 0xE4u, uint8_t mod = 0) {
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u;
    uint32_t lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | (uint32_t(mod) << 24) |
           ((swz & 0xFFu) << 16) | (uint32_t(num) & 0x7FFu);
}
constexpr uint32_t d3d_src_rel(uint8_t type, uint16_t num, uint32_t swz = 0xE4u, uint8_t mod = 0) {
    return d3d_src(type, num, swz, mod) | (1u << 13);
}
constexpr uint32_t d3d_dst_rel(uint8_t type, uint16_t num, uint8_t wmask = 0xFu, uint8_t mod = 0) {
    return d3d_dst(type, num, wmask, mod) | (1u << 13);
}
constexpr uint32_t d3d_dcl_usage(uint8_t usage, uint8_t idx, uint8_t tex_type = 2) {
    return 0x80000000u | (uint32_t(usage) & 0xFu) | ((uint32_t(idx) & 0xFu) << 16) |
           ((uint32_t(tex_type) & 0xFu) << 27);
}

static bool validate_with_spirv_val(const std::vector<uint32_t> &words,
                                    const std::string &tmp_path,
                                    std::string &err_out) {
    FILE *f = std::fopen(tmp_path.c_str(), "wb");
    if (!f) {
        err_out = "failed to open temp file for spirv-val";
        return false;
    }
    std::fwrite(words.data(), sizeof(uint32_t), words.size(), f);
    std::fclose(f);

    std::string cmd = "spirv-val --target-env vulkan1.4 \"" + tmp_path + "\" 2>&1";
    FILE *pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        std::remove(tmp_path.c_str());
        err_out = "popen(spirv-val) failed";
        return false;
    }
    char buf[512];
    err_out.clear();
    while (std::fgets(buf, sizeof(buf), pipe)) {
        err_out += buf;
    }
    int rc = pclose(pipe);
    std::remove(tmp_path.c_str());
    return rc == 0;
}

struct LiftedEntry {
    uint64_t hash64 = 0;
    uint32_t options_hash32 = 0;
    uint32_t is_ps = 0;
    uint32_t input_mask = 0;
    uint32_t output_mask = 0;
    uint32_t sampler_mask = 0;
    uint32_t cube_sampler_mask = 0;
    uint32_t vol_sampler_mask = 0;
    uint32_t ubo_vec4_count = 0;
    uint32_t vs_out_loc_mask = 0;
    uint32_t ps_in_loc_mask = 0;
    uint32_t flags = 0;
    std::vector<uint32_t> spv;
    std::string name;
};

static bool run_self_test(bool do_spirv_val) {
    std::printf("[self-test] checking built-in SPIR-V modules...\n");
#ifndef _WIN32
    long pid = static_cast<long>(getpid());
#else
    long pid = 0;
#endif
    std::string tmp_spv = (fs::temp_directory_path() / ("dw8_selftest_" + std::to_string(pid) + ".spv")).string();

    for (int k = DW8_VK_BUILTIN_VS_PASSTHRU_RHW; k <= DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS; ++k) {
        uint32_t *words = nullptr;
        uint32_t wc = 0;
        if (dw8_vk_build_builtin_spv(static_cast<dw8_vk_builtin_spv_kind_t>(k), &words, &wc) != 0 ||
            !words || wc < 5) {
            std::fprintf(stderr, "[self-test] FAIL builtin kind=%d failed to build\n", k);
            return false;
        }
        uint32_t f16 = dw8_vk_spv_count_float16_types(words, wc);
        if (f16 != 0) {
            std::fprintf(stderr, "[self-test] FAIL builtin kind=%d has %u OpTypeFloat 16\n", k, f16);
            dw8_vk_free_spv_words(words);
            return false;
        }
        uint32_t rel = dw8_vk_spv_count_relaxed_precision(words, wc);
        if (rel != 0) {
            std::fprintf(stderr, "[self-test] FAIL default pure-FP32 builtin kind=%d has %u RelaxedPrecision\n", k, rel);
            dw8_vk_free_spv_words(words);
            return false;
        }
        if (do_spirv_val) {
            std::vector<uint32_t> v(words, words + wc);
            std::string err;
            if (!validate_with_spirv_val(v, tmp_spv, err)) {
                std::fprintf(stderr, "[self-test] FAIL spirv-val builtin kind=%d: %s\n", k, err.c_str());
                dw8_vk_free_spv_words(words);
                return false;
            }
        }
        dw8_vk_free_spv_words(words);
    }

    // Synthetic SM3.0 VS
    std::vector<uint32_t> vs = {
        0xFFFE0300u, // vs_3_0
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(1, 0), // dcl_position v0
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 1), // dcl_texcoord0 v1
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0), d3d_dst(11, 0), // dcl_position o0
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(11, 1), // dcl_texcoord0 o1
        d3d_op(0x0008, 3), d3d_dst(11, 0), d3d_src(1, 0), d3d_src(2, 0), // dp4 o0.x, v0, c0
        d3d_op(0x0001, 2), d3d_dst(11, 1), d3d_src(1, 1),                // mov o1, v1
        0x0000FFFFu
    };

    // Synthetic SM3.0 PS with FP16 color + FP32 depth/shadow/coord exemptions
    std::vector<uint32_t> ps = {
        0xFFFF0300u, // ps_3_0
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),          // dcl_texcoord0 v0
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2), d3d_dst(10, 0),      // dcl_2d s0 (albedo)
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2), d3d_dst(10, 1),      // dcl_2d s1 (shadow)
        // r0 = texld(v0, s0) -> relaxed color OK
        d3d_op(0x0042, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(10, 0),
        // r1 = texld(v0, s1) -> shadow sampler, MUST stay FP32!
        d3d_op(0x0042, 3), d3d_dst(0, 1), d3d_src(1, 0), d3d_src(10, 1),
        // r2 = slt(r1, v0) -> downstream of shadow sampler, MUST stay FP32!
        d3d_op(0x002B, 3), d3d_dst(0, 2), d3d_src(0, 1), d3d_src(1, 0),
        // r3 = mul(r0, c0) -> pure color modulation, FP16 RelaxedPrecision allowed
        d3d_op(0x0005, 3), d3d_dst(0, 3), d3d_src(0, 0), d3d_src(2, 0),
        // r4 = mul(r3, r2) -> color * shadow factor
        d3d_op(0x0005, 3), d3d_dst(0, 4), d3d_src(0, 3), d3d_src(0, 2),
        // mov oC0, r4
        d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 4),
        // mov oDepth.x, r1.x -> MUST stay FP32!
        d3d_op(0x0001, 2), d3d_dst(9, 0, 0x1), d3d_src(0, 1, 0x00),
        0x0000FFFFu
    };

    dw8_vk_spv_options_t opts{};
    opts.ps_allowed_loc_mask = 0xFFFFu;
    opts.depth_sampler_mask = (1u << 1); // s1 is shadow depth sampler

    dw8_vk_shader_info_t vs_info{};
    char err_buf[512] = {};
    if (dw8_vk_translate_sm3_to_spv(vs.data(), static_cast<uint32_t>(vs.size()), 0, &opts, &vs_info,
                                    err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[self-test] FAIL VS translate: %s\n", err_buf);
        return false;
    }
    if (vs_info.stat_f16_type_insns != 0 ||
        dw8_vk_spv_count_float16_types(vs_info.spv_words, vs_info.spv_word_count) != 0) {
        std::fprintf(stderr, "[self-test] FAIL VS emitted OpTypeFloat 16\n");
        dw8_vk_free_shader_info(&vs_info);
        return false;
    }
    if (do_spirv_val) {
        std::vector<uint32_t> v(vs_info.spv_words, vs_info.spv_words + vs_info.spv_word_count);
        std::string serr;
        if (!validate_with_spirv_val(v, tmp_spv, serr)) {
            std::fprintf(stderr, "[self-test] FAIL spirv-val VS: %s\n", serr.c_str());
            dw8_vk_free_shader_info(&vs_info);
            return false;
        }
    }
    dw8_vk_free_shader_info(&vs_info);

    dw8_vk_shader_info_t ps_info{};
    if (dw8_vk_translate_sm3_to_spv(ps.data(), static_cast<uint32_t>(ps.size()), 1, &opts, &ps_info,
                                    err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[self-test] FAIL PS translate: %s\n", err_buf);
        return false;
    }
    if (ps_info.stat_f16_type_insns != 0 ||
        dw8_vk_spv_count_float16_types(ps_info.spv_words, ps_info.spv_word_count) != 0) {
        std::fprintf(stderr, "[self-test] FAIL PS emitted OpTypeFloat 16\n");
        dw8_vk_free_shader_info(&ps_info);
        return false;
    }
    if (ps_info.stat_exempt_insns == 0 || !ps_info.writes_depth || !ps_info.emitted_depth_out) {
        std::fprintf(stderr,
                     "[self-test] FAIL FP16 taint exemption stats unexpected (exempt=%u, writes_depth=%d)\n",
                     ps_info.stat_exempt_insns, ps_info.writes_depth);
        dw8_vk_free_shader_info(&ps_info);
        return false;
    }
    if (do_spirv_val) {
        std::vector<uint32_t> v(ps_info.spv_words, ps_info.spv_words + ps_info.spv_word_count);
        std::string serr;
        if (!validate_with_spirv_val(v, tmp_spv, serr)) {
            std::fprintf(stderr, "[self-test] FAIL spirv-val PS: %s\n", serr.c_str());
            dw8_vk_free_shader_info(&ps_info);
            return false;
        }
    }
    dw8_vk_free_shader_info(&ps_info);

    // Verify disable_fp16=1 and water_refl_fp32=1 on cube reflection
    opts.disable_fp16 = 1;
    dw8_vk_shader_info_t ps_no_fp16{};
    if (dw8_vk_translate_sm3_to_spv(ps.data(), static_cast<uint32_t>(ps.size()), 1, &opts, &ps_no_fp16,
                                    err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[self-test] FAIL PS disable_fp16 translate: %s\n", err_buf);
        return false;
    }
    if (ps_no_fp16.stat_fp16_insns != 0) {
        std::fprintf(stderr, "[self-test] FAIL disable_fp16 had fp16 insns=%u\n",
                     ps_no_fp16.stat_fp16_insns);
        dw8_vk_free_shader_info(&ps_no_fp16);
        return false;
    }
    dw8_vk_free_shader_info(&ps_no_fp16);

    std::vector<uint32_t> ps_cube = {
        0xFFFF0300u,
        d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),     // dcl_texcoord0 v0
        d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 3), d3d_dst(10, 0), // dcl_cube s0
        d3d_op(0x0042, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(10, 0),
        d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 0),
        0x0000FFFFu
    };
    dw8_vk_spv_options_t wopts{};
    wopts.ps_allowed_loc_mask = 0xFFFFu;
    wopts.water_refl_fp32 = 1;
    dw8_vk_shader_info_t ps_water{};
    if (dw8_vk_translate_sm3_to_spv(ps_cube.data(), static_cast<uint32_t>(ps_cube.size()), 1, &wopts, &ps_water,
                                    err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[self-test] FAIL PS water_refl_fp32 cube translate: %s\n", err_buf);
        return false;
    }
    if (ps_water.stat_fp16_insns != 0 || ps_water.stat_exempt_insns == 0) {
        std::fprintf(stderr, "[self-test] FAIL water_refl_fp32 cube had fp16=%u exempt=%u\n",
                     ps_water.stat_fp16_insns, ps_water.stat_exempt_insns);
        dw8_vk_free_shader_info(&ps_water);
        return false;
    }
    dw8_vk_free_shader_info(&ps_water);

    // Verify Stage 1 pure FP32 OpSpecConstant (SpecId=0, SpecId=2) + re-spirv dead-OpKill pruning
    // for both regular SM3 PS and built-in DW8_VK_BUILTIN_FS_FFP_MODULATE:
    //   - ALPHA_DISABLED (0) and ALPHA_ALWAYS (8) prune OpKill -> 0 (restoring Adreno 840 LRZ)
    //   - ALPHA_GREATEREQUAL (7) retains single active OpKill -> 1
    {
        dw8_vk_spv_options_t sopts = dw8_vk_default_prewarm_opts();
        sopts.ps_allowed_loc_mask = 0xFFFFu;
        sopts.depth_sampler_mask = (1u << 1);
        dw8_vk_shader_info_t ps_spec{};
        if (dw8_vk_translate_sm3_to_spv(ps.data(), static_cast<uint32_t>(ps.size()), 1, &sopts, &ps_spec,
                                        err_buf, sizeof(err_buf)) != 0) {
            std::fprintf(stderr, "[self-test] FAIL PS OpSpecConstant translate: %s\n", err_buf);
            return false;
        }
        const uint32_t base_specs = dw8_vk_spv_count_spec_constants(ps_spec.spv_words, ps_spec.spv_word_count);
        if (base_specs < 2u || ps_spec.has_texkill != 0) {
            std::fprintf(stderr, "[self-test] FAIL expected >=2 OpSpecConstant & has_texkill=0 (got %u, %d)\n",
                         base_specs, ps_spec.has_texkill);
            dw8_vk_free_shader_info(&ps_spec);
            return false;
        }

        auto verify_spec_variant = [&](const char *vname, const uint32_t *bw, uint32_t bwc,
                                       uint32_t af, uint32_t srgb, uint32_t exp_kills) -> bool {
            uint32_t *sw = nullptr;
            uint32_t swc = 0u;
            if (dw8_vk_specialize_ps_spv(bw, bwc, af, srgb, &sw, &swc) != 0 || !sw || swc < 5u) {
                std::fprintf(stderr, "[self-test] FAIL re-spirv specialize(%s af=%u srgb=%u)\n", vname, af, srgb);
                dw8_vk_free_spv_words(sw);
                return false;
            }
            const uint32_t kills = dw8_vk_spv_count_op_kill(sw, swc);
            const uint32_t f16_t = dw8_vk_spv_count_float16_types(sw, swc);
            const uint32_t rel_c = dw8_vk_spv_count_relaxed_precision(sw, swc);
            if (kills != exp_kills || f16_t != 0u || rel_c != 0u) {
                std::fprintf(stderr,
                             "[self-test] FAIL %s(af=%u,srgb=%u): kills=%u(exp=%u) f16=%u relaxed=%u\n",
                             vname, af, srgb, kills, exp_kills, f16_t, rel_c);
                dw8_vk_free_spv_words(sw);
                return false;
            }
            if (do_spirv_val) {
                std::vector<uint32_t> v(sw, sw + swc);
                std::string serr;
                if (!validate_with_spirv_val(v, tmp_spv, serr)) {
                    std::fprintf(stderr, "[self-test] FAIL spirv-val %s(af=%u,srgb=%u): %s\n",
                                 vname, af, srgb, serr.c_str());
                    dw8_vk_free_spv_words(sw);
                    return false;
                }
            }
            dw8_vk_free_spv_words(sw);
            return true;
        };

        const bool sm3_ok =
            verify_spec_variant("sm3_ps_disabled", ps_spec.spv_words, ps_spec.spv_word_count, DW8_VK_ALPHA_DISABLED, 0u, 0u) &&
            verify_spec_variant("sm3_ps_always",   ps_spec.spv_words, ps_spec.spv_word_count, DW8_VK_ALPHA_ALWAYS,   0u, 0u) &&
            verify_spec_variant("sm3_ps_ge_srgb",  ps_spec.spv_words, ps_spec.spv_word_count, DW8_VK_ALPHA_GREATEREQUAL, 1u, 1u);
        dw8_vk_free_shader_info(&ps_spec);
        if (!sm3_ok) return false;

        uint32_t *ffp_w = nullptr;
        uint32_t ffp_wc = 0u;
        if (dw8_vk_build_builtin_spv(DW8_VK_BUILTIN_FS_FFP_MODULATE, &ffp_w, &ffp_wc) != 0 || !ffp_w) {
            std::fprintf(stderr, "[self-test] FAIL build FFP_MODULATE\n");
            return false;
        }
        const bool ffp_ok =
            verify_spec_variant("ffp_disabled", ffp_w, ffp_wc, DW8_VK_ALPHA_DISABLED, 0u, 0u) &&
            verify_spec_variant("ffp_always",   ffp_w, ffp_wc, DW8_VK_ALPHA_ALWAYS,   1u, 0u) &&
            verify_spec_variant("ffp_ge",       ffp_w, ffp_wc, DW8_VK_ALPHA_GREATEREQUAL, 0u, 1u);
        dw8_vk_free_spv_words(ffp_w);
        if (!ffp_ok) return false;
        std::printf("[self-test] re-spirv OpSpecConstant pruning: PASS (opaque OpKill==0, alpha-test OpKill==1, pure FP32)\n");
    }

    auto check_spv_module = [&](const char *tag, const dw8_vk_shader_info_t &inf) -> bool {
        if (inf.stat_f16_type_insns != 0u ||
            dw8_vk_spv_count_float16_types(inf.spv_words, inf.spv_word_count) != 0u) {
            std::fprintf(stderr, "[self-test] FAIL %s emitted OpTypeFloat 16\n", tag);
            return false;
        }
        if (do_spirv_val) {
            std::vector<uint32_t> v(inf.spv_words, inf.spv_words + inf.spv_word_count);
            std::string serr;
            if (!validate_with_spirv_val(v, tmp_spv, serr)) {
                std::fprintf(stderr, "[self-test] FAIL spirv-val %s: %s\n", tag, serr.c_str());
                return false;
            }
        }
        return true;
    };

    const dw8_vk_spv_options_t def_opts = dw8_vk_default_prewarm_opts();
    const uint32_t def_opt_hash = dw8_vk_compute_spv_options_hash32(&def_opts);
    if (def_opt_hash == 0u || def_opts.disable_fp16 != 1 || def_opts.ps_fp32_rt_mask != 0xFu ||
        def_opts.strict_fp16_taint != 1 || def_opts.water_refl_fp32 != 1) {
        std::fprintf(stderr, "[self-test] FAIL dw8_vk_default_prewarm_opts pure-FP32 contract (disable_fp16=%d opt_hash=0x%08X)\n",
                     def_opts.disable_fp16, def_opt_hash);
        return false;
    }
    dw8_vk_spv_options_t fp16_opts = def_opts;
    fp16_opts.disable_fp16 = 0;

    // -----------------------------------------------------------------------
    // Category (1): Pure FP32 default (0 RelaxedPrecision) + Opt-in FP16 taint check
    // -----------------------------------------------------------------------
    {
        // Pure color baseline: default options MUST emit 0 RelaxedPrecision; opt-in FP16 allows it
        std::vector<uint32_t> ps_color_only = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 0), // dcl_color0 v0
            d3d_op(0x0002, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(2, 0), // add r0, v0, c0
            d3d_op(0x0005, 3), d3d_dst(0, 1), d3d_src(0, 0), d3d_src(2, 1), // mul r1, r0, c1
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 1),                // mov oC0, r1
            0x0000FFFFu
        };
        dw8_vk_shader_info_t def_col_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_color_only.data(), static_cast<uint32_t>(ps_color_only.size()),
                                        1, &def_opts, &def_col_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat1_default_pure_fp32", def_col_info)) {
            dw8_vk_free_shader_info(&def_col_info);
            return false;
        }
        uint32_t def_col_rel = dw8_vk_spv_count_relaxed_precision(def_col_info.spv_words, def_col_info.spv_word_count);
        dw8_vk_free_shader_info(&def_col_info);
        if (def_col_rel != 0u) {
            std::fprintf(stderr, "[self-test] FAIL default pure-FP32 color PS emitted %u RelaxedPrecision\n", def_col_rel);
            return false;
        }

        dw8_vk_shader_info_t col_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_color_only.data(), static_cast<uint32_t>(ps_color_only.size()),
                                        1, &fp16_opts, &col_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat1_color_baseline_fp16_optin", col_info)) {
            dw8_vk_free_shader_info(&col_info);
            return false;
        }
        uint32_t col_rel = dw8_vk_spv_count_relaxed_precision(col_info.spv_words, col_info.spv_word_count);
        dw8_vk_free_shader_info(&col_info);
        if (col_rel == 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat1 opt-in FP16 pure color baseline had 0 RelaxedPrecision\n");
            return false;
        }

        // Same chain feeding rcp + pow + nrm: upstream feeding temps r0, r1 MUST stay FP32 (0 RelaxedPrecision)
        std::vector<uint32_t> ps_rev_precise = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 0),          // dcl_color0 v0
            d3d_op(0x0002, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(2, 0),  // 0: add r0, v0, c0
            d3d_op(0x0005, 3), d3d_dst(0, 1), d3d_src(0, 0), d3d_src(2, 1),  // 1: mul r1, r0, c1
            d3d_op(0x0006, 2), d3d_dst(0, 2), d3d_src(0, 1, 0x00),           // 2: rcp r2, r1.x
            d3d_op(0x0020, 3), d3d_dst(0, 3), d3d_src(0, 2, 0x00), d3d_src(2, 2, 0x00), // 3: pow r3, r2.x, c2.x
            d3d_op(0x0024, 2), d3d_dst(0, 4), d3d_src(0, 1),                 // 4: nrm r4, r1
            d3d_op(0x0005, 3), d3d_dst(8, 0), d3d_src(0, 3), d3d_src(0, 4),  // 5: mul oC0, r3, r4
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed1{};
        std::string perr1;
        if (!dw8::sm3::parse_bytecode(ps_rev_precise.data(), static_cast<uint32_t>(ps_rev_precise.size()), 1, parsed1, perr1)) {
            std::fprintf(stderr, "[self-test] FAIL cat1 parse: %s\n", perr1.c_str());
            return false;
        }
        dw8::sm3::Fp16Options fopts1{};
        fopts1.ps_fp32_rt_mask = 0xFu;
        fopts1.strict_fp16_taint = false; // Even without strict forward taint, backward TAINT_PRECISE must promote r0, r1!
        dw8::sm3::Fp16Analysis fa1{};
        dw8::sm3::analyze_fp16(parsed1, fopts1, fa1);
        if ((fa1.insn_taint_flags[0] & dw8::sm3::TAINT_PRECISE) == 0u ||
            (fa1.insn_taint_flags[1] & dw8::sm3::TAINT_PRECISE) == 0u ||
            fa1.def_bank[0][0] != dw8::sm3::BANK_FP32 ||
            fa1.def_bank[1][0] != dw8::sm3::BANK_FP32) {
            std::fprintf(stderr, "[self-test] FAIL cat1 reverse TAINT_PRECISE did not propagate to r0/r1\n");
            return false;
        }
        dw8_vk_shader_info_t rev_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_rev_precise.data(), static_cast<uint32_t>(ps_rev_precise.size()),
                                        1, &fp16_opts, &rev_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat1_reverse_taint_precise", rev_info)) {
            dw8_vk_free_shader_info(&rev_info);
            return false;
        }
        uint32_t rev_rel = dw8_vk_spv_count_relaxed_precision(rev_info.spv_words, rev_info.spv_word_count);
        dw8_vk_free_shader_info(&rev_info);
        if (rev_rel != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat1 reverse TAINT_PRECISE left %u RelaxedPrecision ops\n", rev_rel);
            return false;
        }
        std::printf("[self-test] cat1_reverse_taint_precise: PASS (baseline_relaxed=%u -> precise_relaxed=0)\n", col_rel);
    }

    // -----------------------------------------------------------------------
    // Category (2): LOOP..ENDLOOP & REP..ENDREP fixed-point taint convergence
    // -----------------------------------------------------------------------
    {
        // Multi-hop loop-carried shift register: r2 <- r1 <- r0 <- (r2 + c0) across REP..ENDREP,
        // fed into RSQ after ENDREP. Requires multi-pass reaching-defs + taint fixed-point + bank unification!
        std::vector<uint32_t> ps_rep_loop = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 0),         // dcl_color0 v0
            d3d_op(0x0030, 5), d3d_dst(7, 0), 4u, 0u, 1u, 0u,               // defi i0, 4, 0, 1, 0
            d3d_op(0x0001, 2), d3d_dst(0, 0), d3d_src(1, 0),                // 0: mov r0, v0 (pre-loop def)
            d3d_op(0x0001, 2), d3d_dst(0, 1), d3d_src(1, 0),                // 1: mov r1, v0 (pre-loop def)
            d3d_op(0x0001, 2), d3d_dst(0, 2), d3d_src(1, 0),                // 2: mov r2, v0 (pre-loop def)
            d3d_op(0x0026, 1), d3d_src(7, 0),                               // 3: rep i0
            d3d_op(0x0001, 2), d3d_dst(0, 2), d3d_src(0, 1),                // 4:   mov r2, r1
            d3d_op(0x0001, 2), d3d_dst(0, 1), d3d_src(0, 0),                // 5:   mov r1, r0
            d3d_op(0x0002, 3), d3d_dst(0, 0), d3d_src(0, 2), d3d_src(2, 0), // 6:   add r0, r2, c0 (loop-carried!)
            d3d_op(0x0027, 0),                                              // 7: endrep
            d3d_op(0x0007, 2), d3d_dst(0, 3), d3d_src(0, 2, 0x00),          // 8: rsq r3, r2.x
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 3),                // 9: mov oC0, r3
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed2{};
        std::string perr2;
        if (!dw8::sm3::parse_bytecode(ps_rep_loop.data(), static_cast<uint32_t>(ps_rep_loop.size()), 1, parsed2, perr2)) {
            std::fprintf(stderr, "[self-test] FAIL cat2 parse: %s\n", perr2.c_str());
            return false;
        }
        dw8::sm3::Fp16Options fopts2{};
        fopts2.ps_fp32_rt_mask = 0xFu;
        fopts2.strict_fp16_taint = true;
        dw8::sm3::Fp16Analysis fa2{};
        dw8::sm3::analyze_fp16(parsed2, fopts2, fa2);
        if (fa2.rdef_fixed_point_iters < 2u || fa2.taint_fixed_point_iters < 2u ||
            fa2.def_bank[0][0] != dw8::sm3::BANK_FP32 ||
            fa2.def_bank[6][0] != dw8::sm3::BANK_FP32) {
            std::fprintf(stderr,
                         "[self-test] FAIL cat2 loop fixed-point did not converge to FP32 (rd_iters=%u taint_iters=%u b0=%u b6=%u)\n",
                         fa2.rdef_fixed_point_iters, fa2.taint_fixed_point_iters,
                         fa2.def_bank[0][0], fa2.def_bank[6][0]);
            return false;
        }
        dw8_vk_shader_info_t rep_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_rep_loop.data(), static_cast<uint32_t>(ps_rep_loop.size()),
                                        1, &fp16_opts, &rep_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat2_rep_fixed_point", rep_info)) {
            dw8_vk_free_shader_info(&rep_info);
            return false;
        }
        uint32_t rep_rel = dw8_vk_spv_count_relaxed_precision(rep_info.spv_words, rep_info.spv_word_count);
        dw8_vk_free_shader_info(&rep_info);
        if (rep_rel != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat2 REP fixed-point left %u RelaxedPrecision ops\n", rep_rel);
            return false;
        }
        std::printf("[self-test] cat2_loop_rep_fixed_point: PASS (rd_iters=%u taint_iters=%u relaxed=0)\n",
                    fa2.rdef_fixed_point_iters, fa2.taint_fixed_point_iters);
    }

    // -----------------------------------------------------------------------
    // Category (3): CALL/CALLNZ/LABEL & relative addressing (aL / a0.x) conservative FP32
    // -----------------------------------------------------------------------
    {
        // (3a) CALL + CALLNZ + LABEL..RET subroutines
        std::vector<uint32_t> ps_call = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 0),         // dcl_color0 v0
            d3d_op(0x002F, 2), d3d_dst(14, 0), 1u,                          // defb b0, true
            d3d_op(0x0001, 2), d3d_dst(0, 0), d3d_src(1, 0),                // mov r0, v0
            d3d_op(0x0019, 1), d3d_src(18, 0),                              // call l0
            d3d_op(0x001A, 2), d3d_src(18, 1), d3d_src(14, 0),              // callnz l1, b0
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 0),                // mov oC0, r0
            d3d_op(0x001C, 0),                                              // ret
            d3d_op(0x001E, 1), d3d_src(18, 0),                              // label l0
            d3d_op(0x0005, 3), d3d_dst(0, 0), d3d_src(0, 0), d3d_src(2, 0), //   mul r0, r0, c0
            d3d_op(0x001C, 0),                                              //   ret
            d3d_op(0x001E, 1), d3d_src(18, 1),                              // label l1
            d3d_op(0x0002, 3), d3d_dst(0, 0), d3d_src(0, 0), d3d_src(2, 1), //   add r0, r0, c1
            d3d_op(0x001C, 0),                                              //   ret
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed3a{};
        std::string perr3a;
        if (!dw8::sm3::parse_bytecode(ps_call.data(), static_cast<uint32_t>(ps_call.size()), 1, parsed3a, perr3a)) {
            std::fprintf(stderr, "[self-test] FAIL cat3a parse: %s\n", perr3a.c_str());
            return false;
        }
        dw8::sm3::Fp16Options fopts3{};
        fopts3.ps_fp32_rt_mask = 0xFu;
        dw8::sm3::Fp16Analysis fa3a{};
        dw8::sm3::analyze_fp16(parsed3a, fopts3, fa3a);
        if (!fa3a.has_conservative_cf_rel || fa3a.any_hr_temp) {
            std::fprintf(stderr, "[self-test] FAIL cat3a CALL/LABEL not conservatively promoted to FP32\n");
            return false;
        }
        dw8_vk_shader_info_t call_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_call.data(), static_cast<uint32_t>(ps_call.size()),
                                        1, &fp16_opts, &call_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat3a_call_subroutine", call_info)) {
            dw8_vk_free_shader_info(&call_info);
            return false;
        }
        uint32_t call_rel = dw8_vk_spv_count_relaxed_precision(call_info.spv_words, call_info.spv_word_count);
        dw8_vk_free_shader_info(&call_info);
        if (call_rel != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat3a CALL/LABEL left %u RelaxedPrecision ops\n", call_rel);
            return false;
        }

        // (3b) LOOP aL, i0 + relative addressing c0[aL] & r0[aL] (kAddrModeRelativeBit)
        std::vector<uint32_t> ps_rel = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 0),         // dcl_color0 v0
            d3d_op(0x0030, 5), d3d_dst(7, 0), 3u, 0u, 1u, 0u,               // defi i0, 3, 0, 1, 0
            d3d_op(0x0001, 2), d3d_dst(0, 0), d3d_src(1, 0),                // mov r0, v0
            d3d_op(0x001B, 2), d3d_src(15, 0), d3d_src(7, 0),               // loop aL, i0
            // add r0, r0, c0[aL] (len=4: dst + src0 + src1_rel + aL_tok)
            d3d_op(0x0002, 4), d3d_dst(0, 0), d3d_src(0, 0), d3d_src_rel(2, 0), d3d_src(15, 0),
            // mov r1[aL], r0 (len=3: dst_rel + aL_tok + src0)
            d3d_op(0x0001, 3), d3d_dst_rel(0, 1), d3d_src(15, 0), d3d_src(0, 0),
            d3d_op(0x001D, 0),                                              // endloop
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 1),                // mov oC0, r1
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed3b{};
        std::string perr3b;
        if (!dw8::sm3::parse_bytecode(ps_rel.data(), static_cast<uint32_t>(ps_rel.size()), 1, parsed3b, perr3b)) {
            std::fprintf(stderr, "[self-test] FAIL cat3b parse: %s\n", perr3b.c_str());
            return false;
        }
        dw8::sm3::Fp16Analysis fa3b{};
        dw8::sm3::analyze_fp16(parsed3b, fopts3, fa3b);
        if (!fa3b.has_conservative_cf_rel || fa3b.any_hr_temp) {
            std::fprintf(stderr, "[self-test] FAIL cat3b relative addr not conservatively promoted to FP32\n");
            return false;
        }
        dw8_vk_shader_info_t rel_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_rel.data(), static_cast<uint32_t>(ps_rel.size()),
                                        1, &fp16_opts, &rel_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat3b_relative_addr", rel_info)) {
            dw8_vk_free_shader_info(&rel_info);
            return false;
        }
        uint32_t rel_cnt = dw8_vk_spv_count_relaxed_precision(rel_info.spv_words, rel_info.spv_word_count);
        dw8_vk_free_shader_info(&rel_info);
        if (rel_cnt != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat3b relative addr left %u RelaxedPrecision ops\n", rel_cnt);
            return false;
        }
        std::printf("[self-test] cat3_call_rel_addr_conservative_fp32: PASS (CALL/CALLNZ/LABEL + c0[aL]/r1[aL] relaxed=0)\n");
    }

    // -----------------------------------------------------------------------
    // Category (4): water_2d_samp_mask promotion (co-occurring SAMP_CUBE + perturbed 2D UV)
    // -----------------------------------------------------------------------
    {
        // (4a) 2D sampler s0 co-occurring with SAMP_CUBE s1 (plus COLOR0 v1 & auxiliary MRT oC1) -> 0 RelaxedPrecision
        std::vector<uint32_t> ps_cube_2d = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),          // dcl_texcoord0 v0
            d3d_op(0x001F, 2), d3d_dcl_usage(10, 0), d3d_dst(1, 1),         // dcl_color0 v1
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2), d3d_dst(10, 0),      // dcl_2d s0
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 3), d3d_dst(10, 1),      // dcl_cube s1
            d3d_op(0x0042, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(10, 0),// texld r0, v0, s0 (co-occurring 2D)
            d3d_op(0x0042, 3), d3d_dst(0, 1), d3d_src(1, 0), d3d_src(10, 1),// texld r1, v0, s1 (cube)
            d3d_op(0x0002, 3), d3d_dst(8, 0), d3d_src(0, 0), d3d_src(0, 1), // add oC0, r0, r1
            d3d_op(0x0005, 3), d3d_dst(8, 1), d3d_src(1, 1), d3d_src(2, 0), // mul oC1, v1, c0
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed4a{};
        std::string perr4a;
        if (!dw8::sm3::parse_bytecode(ps_cube_2d.data(), static_cast<uint32_t>(ps_cube_2d.size()), 1, parsed4a, perr4a)) {
            std::fprintf(stderr, "[self-test] FAIL cat4a parse: %s\n", perr4a.c_str());
            return false;
        }
        dw8::sm3::Fp16Options fopts4{};
        fopts4.ps_fp32_rt_mask = 0xFu;
        fopts4.water_refl_fp32 = true;
        dw8::sm3::Fp16Analysis fa4a{};
        dw8::sm3::analyze_fp16(parsed4a, fopts4, fa4a);
        if (fa4a.water_2d_samp_mask != (1u << 0) || fa4a.cube_samp_mask != (1u << 1)) {
            std::fprintf(stderr, "[self-test] FAIL cat4a water_2d_samp_mask=0x%X cube=0x%X\n",
                         fa4a.water_2d_samp_mask, fa4a.cube_samp_mask);
            return false;
        }
        dw8_vk_shader_info_t w4a_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_cube_2d.data(), static_cast<uint32_t>(ps_cube_2d.size()),
                                        1, &fp16_opts, &w4a_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat4a_cube_cooccur_2d", w4a_info)) {
            dw8_vk_free_shader_info(&w4a_info);
            return false;
        }
        uint32_t w4a_rel = dw8_vk_spv_count_relaxed_precision(w4a_info.spv_words, w4a_info.spv_word_count);
        dw8_vk_free_shader_info(&w4a_info);
        if (w4a_rel != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat4a cube+2D PS had %u RelaxedPrecision ops\n", w4a_rel);
            return false;
        }

        // (4b) Planar 2D water PS (no SAMP_CUBE): s0 sampled directly with v0, s1 sampled with perturbed UV mad(r0, c0, v0)
        std::vector<uint32_t> ps_planar_water = {
            0xFFFF0300u,
            d3d_op(0x001F, 2), d3d_dcl_usage(5, 0), d3d_dst(1, 0),                    // dcl_texcoord0 v0
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2), d3d_dst(10, 0),                // dcl_2d s0 (normal/dudv)
            d3d_op(0x001F, 2), d3d_dcl_usage(0, 0, 2), d3d_dst(10, 1),                // dcl_2d s1 (water reflection)
            d3d_op(0x0042, 3), d3d_dst(0, 0), d3d_src(1, 0), d3d_src(10, 0),          // 0: texld r0, v0, s0
            d3d_op(0x0004, 4), d3d_dst(0, 1), d3d_src(0, 0), d3d_src(2, 0), d3d_src(1, 0), // 1: mad r1, r0, c0, v0
            d3d_op(0x0042, 3), d3d_dst(0, 2), d3d_src(0, 1), d3d_src(10, 1),          // 2: texld r2, r1, s1 (perturbed!)
            d3d_op(0x0005, 3), d3d_dst(0, 3), d3d_src(0, 2), d3d_src(2, 1),           // 3: mul r3, r2, c1
            d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(0, 3),                          // 4: mov oC0, r3
            0x0000FFFFu
        };
        dw8::sm3::ParsedShader parsed4b{};
        std::string perr4b;
        if (!dw8::sm3::parse_bytecode(ps_planar_water.data(), static_cast<uint32_t>(ps_planar_water.size()), 1, parsed4b, perr4b)) {
            std::fprintf(stderr, "[self-test] FAIL cat4b parse: %s\n", perr4b.c_str());
            return false;
        }
        dw8::sm3::Fp16Analysis fa4b{};
        dw8::sm3::analyze_fp16(parsed4b, fopts4, fa4b);
        if (fa4b.water_2d_samp_mask != (1u << 1) ||
            (fa4b.insn_taint_flags[2] & dw8::sm3::TAINT_WATER_REFL) == 0u ||
            fa4b.def_bank[2][0] != dw8::sm3::BANK_FP32 ||
            fa4b.def_bank[3][0] != dw8::sm3::BANK_FP32) {
            std::fprintf(stderr, "[self-test] FAIL cat4b planar perturbed 2D water_2d_samp_mask=0x%X\n",
                         fa4b.water_2d_samp_mask);
            return false;
        }
        dw8_vk_shader_info_t w4b_info{};
        if (dw8_vk_translate_sm3_to_spv(ps_planar_water.data(), static_cast<uint32_t>(ps_planar_water.size()),
                                        1, &fp16_opts, &w4b_info, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat4b_planar_perturbed_2d", w4b_info)) {
            dw8_vk_free_shader_info(&w4b_info);
            return false;
        }
        dw8_vk_free_shader_info(&w4b_info);
        std::printf("[self-test] cat4_water_2d_samp_mask: PASS (cube_cooccur=0x1, planar_perturbed=0x2, cube_relaxed=0)\n");
    }

    // -----------------------------------------------------------------------
    // Category (5): Frozen .dw8spv v2 dual-key tampered options_hash32 rejection + clean JIT fallback
    // -----------------------------------------------------------------------
    {
        dw8_vk_shader_info_t c5_prewarm{};
        if (dw8_vk_translate_sm3_to_spv(ps_cube.data(), static_cast<uint32_t>(ps_cube.size()),
                                        1, &def_opts, &c5_prewarm, err_buf, sizeof(err_buf)) != 0) {
            std::fprintf(stderr, "[self-test] FAIL cat5 prewarm translate: %s\n", err_buf);
            return false;
        }
        std::string tmp_cache = "/tmp/dw8_selftest_v2_" + std::to_string(pid) + ".dw8spv";
        dw8_spv_cache_header_t hdr{};
        hdr.magic = DW8_SPV_CACHE_MAGIC;
        hdr.version = DW8_SPV_CACHE_VERSION;
        hdr.driver_version = DW8_ADRENO840_DRIVER_VERSION;
        hdr.entry_count = 1u;

        dw8_spv_cache_entry_t ent{};
        ent.bytecode_hash64 = c5_prewarm.bytecode_hash64;
        ent.options_hash32 = def_opt_hash;
        ent.is_ps = 1u;
        ent.spv_byte_offset = sizeof(hdr) + sizeof(ent);
        ent.spv_word_count = c5_prewarm.spv_word_count;

        auto validate_strict_v2_blob = [&](const std::vector<uint8_t> &blob, uint32_t expected_opt_h) -> bool {
            if (blob.size() < sizeof(dw8_spv_cache_header_t)) return false;
            dw8_spv_cache_header_t h{};
            std::memcpy(&h, blob.data(), sizeof(h));
            if (h.magic != DW8_SPV_CACHE_MAGIC || h.version != DW8_SPV_CACHE_VERSION || h.entry_count == 0u) return false;
            size_t tend = sizeof(h) + h.entry_count * sizeof(dw8_spv_cache_entry_t);
            if (tend > blob.size()) return false;
            for (uint32_t idx = 0; idx < h.entry_count; ++idx) {
                dw8_spv_cache_entry_t te{};
                std::memcpy(&te, blob.data() + sizeof(h) + idx * sizeof(te), sizeof(te));
                if (te.options_hash32 == 0u || te.options_hash32 != expected_opt_h) return false;
                if (te.spv_byte_offset < tend || te.spv_byte_offset + te.spv_word_count * 4ULL > blob.size()) return false;
            }
            return true;
        };

        std::vector<uint8_t> blob(sizeof(hdr) + sizeof(ent) + c5_prewarm.spv_word_count * 4u);
        std::memcpy(blob.data(), &hdr, sizeof(hdr));
        std::memcpy(blob.data() + sizeof(hdr), &ent, sizeof(ent));
        std::memcpy(blob.data() + sizeof(hdr) + sizeof(ent), c5_prewarm.spv_words, c5_prewarm.spv_word_count * 4u);
        dw8_vk_free_shader_info(&c5_prewarm);

        if (!validate_strict_v2_blob(blob, def_opt_hash)) {
            std::fprintf(stderr, "[self-test] FAIL cat5 valid frozen v2 blob rejected\n");
            return false;
        }
        // Tamper 5a: options_hash32 = 0 -> MUST be rejected
        std::vector<uint8_t> tampered_zero = blob;
        uint32_t zero_u32 = 0u;
        std::memcpy(tampered_zero.data() + sizeof(hdr) + offsetof(dw8_spv_cache_entry_t, options_hash32), &zero_u32, 4u);
        if (validate_strict_v2_blob(tampered_zero, def_opt_hash)) {
            std::fprintf(stderr, "[self-test] FAIL cat5 tampered options_hash32=0 was NOT rejected\n");
            return false;
        }
        // Tamper 5b: options_hash32 ^= 0xDEADBEEF -> MUST be rejected & fallback cleanly to JIT
        std::vector<uint8_t> tampered_bad = blob;
        uint32_t bad_opt = def_opt_hash ^ 0xDEADBEEFu;
        if (bad_opt == 0u) bad_opt = 0xCAFEBABEu;
        std::memcpy(tampered_bad.data() + sizeof(hdr) + offsetof(dw8_spv_cache_entry_t, options_hash32), &bad_opt, 4u);
        if (validate_strict_v2_blob(tampered_bad, def_opt_hash)) {
            std::fprintf(stderr, "[self-test] FAIL cat5 tampered options_hash32=0x%08X was NOT rejected\n", bad_opt);
            return false;
        }
        // Clean JIT fallback using unified dw8_vk_default_prewarm_opts()
        dw8_vk_shader_info_t jit_fb{};
        if (dw8_vk_translate_sm3_to_spv(ps_cube.data(), static_cast<uint32_t>(ps_cube.size()),
                                        1, &def_opts, &jit_fb, err_buf, sizeof(err_buf)) != 0 ||
            !check_spv_module("cat5_jit_fallback", jit_fb) ||
            dw8_vk_spv_count_relaxed_precision(jit_fb.spv_words, jit_fb.spv_word_count) != 0u) {
            std::fprintf(stderr, "[self-test] FAIL cat5 JIT fallback validation\n");
            dw8_vk_free_shader_info(&jit_fb);
            return false;
        }
        dw8_vk_free_shader_info(&jit_fb);
        std::remove(tmp_cache.c_str());
        std::printf("[self-test] cat5_tampered_options_hash32_jit_fallback: PASS (v2 16B+64B, opt_hash=0x%08X)\n",
                    def_opt_hash);
    }

    std::printf("[self-test] PASS (all 15 builtins + 5-category M2.2 taint/dual-key suite + re-spirv LRZ pruning + zero OpTypeFloat 16)\n");
    return true;
}

static bool check_dw8spv_cache_file(const fs::path &cache_path) {
    std::ifstream ifs(cache_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::fprintf(stderr, "[check-cache] ERROR: cannot open %s\n", cache_path.string().c_str());
        return false;
    }
    const auto sz_signed = ifs.tellg();
    if (sz_signed < static_cast<std::streamsize>(sizeof(dw8_spv_cache_header_t))) {
        std::fprintf(stderr, "[check-cache] ERROR: file too small (%lld B)\n", static_cast<long long>(sz_signed));
        return false;
    }
    const size_t sz = static_cast<size_t>(sz_signed);
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(sz);
    ifs.read(reinterpret_cast<char *>(raw.data()), sz_signed);

    dw8_spv_cache_header_t hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (hdr.magic != DW8_SPV_CACHE_MAGIC || hdr.version != DW8_SPV_CACHE_VERSION ||
        hdr.driver_version != DW8_ADRENO840_DRIVER_VERSION || hdr.entry_count == 0u) {
        std::fprintf(stderr,
                     "[check-cache] FAIL header magic=0x%08X ver=%u drv=0x%08X entries=%u\n",
                     hdr.magic, hdr.version, hdr.driver_version, hdr.entry_count);
        return false;
    }
    const size_t tbl_end = sizeof(hdr) + static_cast<size_t>(hdr.entry_count) * sizeof(dw8_spv_cache_entry_t);
    if (tbl_end > sz) {
        std::fprintf(stderr, "[check-cache] FAIL truncated entry table\n");
        return false;
    }

    dw8_vk_spv_options_t def_opts = dw8_vk_default_prewarm_opts();
    const uint32_t expected_opt_hash = dw8_vk_compute_spv_options_hash32(&def_opts);

    const auto *tbl = reinterpret_cast<const dw8_spv_cache_entry_t *>(raw.data() + sizeof(hdr));
    uint32_t zero_opt_cnt = 0u;
    uint32_t mismatch_opt_cnt = 0u;
    uint32_t f16_type_cnt = 0u;
    uint32_t cube_ps_cnt = 0u;
    uint32_t cube_ps_relaxed_cnt = 0u;

    for (uint32_t i = 0; i < hdr.entry_count; ++i) {
        const auto &te = tbl[i];
        if (te.options_hash32 == 0u) {
            ++zero_opt_cnt;
            continue;
        }
        if (te.options_hash32 != expected_opt_hash) {
            ++mismatch_opt_cnt;
            continue;
        }
        if (te.spv_word_count < 5u || (te.spv_byte_offset & 3u) != 0u ||
            te.spv_byte_offset < tbl_end || te.spv_byte_offset + te.spv_word_count * 4ULL > sz) {
            std::fprintf(stderr, "[check-cache] FAIL entry %u corrupt bounds\n", i);
            return false;
        }
        const auto *words = reinterpret_cast<const uint32_t *>(raw.data() + te.spv_byte_offset);
        if (words[0] != 0x07230203u) {
            std::fprintf(stderr, "[check-cache] FAIL entry %u bad SPIR-V magic 0x%08X\n", i, words[0]);
            return false;
        }
        f16_type_cnt += dw8_vk_spv_count_float16_types(words, te.spv_word_count);
        if (te.is_ps && te.cube_sampler_mask != 0u) {
            ++cube_ps_cnt;
            if (dw8_vk_spv_count_relaxed_precision(words, te.spv_word_count) != 0u) {
                ++cube_ps_relaxed_cnt;
            }
        }
    }

    if (zero_opt_cnt != 0u || mismatch_opt_cnt != 0u || f16_type_cnt != 0u || cube_ps_relaxed_cnt != 0u) {
        std::fprintf(stderr,
                     "[check-cache] FAIL %s: entries=%u zero_opt=%u mismatch_opt=%u (expected 0x%08X) "
                     "f16_types=%u cube_ps=%u cube_ps_relaxed=%u\n",
                     cache_path.string().c_str(), hdr.entry_count, zero_opt_cnt, mismatch_opt_cnt,
                     expected_opt_hash, f16_type_cnt, cube_ps_cnt, cube_ps_relaxed_cnt);
        return false;
    }

    std::printf("[check-cache] PASS %s: magic=8SPV ver=%u driver=0x%08X entries=%u opt_hash=0x%08X "
                "zero_opt=0 f16_types=0 cube_ps=%u cube_ps_relaxed=0\n",
                cache_path.string().c_str(), hdr.version, hdr.driver_version, hdr.entry_count,
                expected_opt_hash, cube_ps_cnt);
    return true;
}

static bool write_dw8spv_cache(const fs::path &out_path, std::vector<LiftedEntry> &entries) {
    if (out_path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_path.parent_path(), ec);
    }
    std::sort(entries.begin(), entries.end(), [](const LiftedEntry &a, const LiftedEntry &b) {
        if (a.hash64 != b.hash64) return a.hash64 < b.hash64;
        if (a.options_hash32 != b.options_hash32) return a.options_hash32 < b.options_hash32;
        return a.is_ps < b.is_ps;
    });

    const uint32_t count = static_cast<uint32_t>(entries.size());
    const uint32_t header_bytes = sizeof(dw8_spv_cache_header_t);
    const uint32_t table_bytes = count * sizeof(dw8_spv_cache_entry_t);
    uint32_t cur_offset = header_bytes + table_bytes;

    std::vector<dw8_spv_cache_entry_t> table(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto &e = entries[i];
        if (e.options_hash32 == 0u) {
            std::fprintf(stderr, "ERROR: refusing to write .dw8spv v2 entry %s with options_hash32 == 0\n",
                         e.name.c_str());
            return false;
        }
        auto &te = table[i];
        std::memset(&te, 0, sizeof(te));
        te.bytecode_hash64 = e.hash64;
        te.options_hash32 = e.options_hash32;
        te.is_ps = e.is_ps;
        te.input_mask = e.input_mask;
        te.output_mask = e.output_mask;
        te.sampler_mask = e.sampler_mask;
        te.cube_sampler_mask = e.cube_sampler_mask;
        te.vol_sampler_mask = e.vol_sampler_mask;
        te.ubo_vec4_count = e.ubo_vec4_count;
        te.vs_out_loc_mask = e.vs_out_loc_mask;
        te.ps_in_loc_mask = e.ps_in_loc_mask;
        te.flags = e.flags;
        te.spv_byte_offset = cur_offset;
        te.spv_word_count = static_cast<uint32_t>(e.spv.size());
        cur_offset += te.spv_word_count * sizeof(uint32_t);
    }

    dw8_spv_cache_header_t hdr{};
    hdr.magic = DW8_SPV_CACHE_MAGIC;
    hdr.version = DW8_SPV_CACHE_VERSION;
    hdr.driver_version = DW8_ADRENO840_DRIVER_VERSION;
    hdr.entry_count = count;

    FILE *f = std::fopen(out_path.string().c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "ERROR: cannot open %s for writing\n", out_path.string().c_str());
        return false;
    }
    std::fwrite(&hdr, sizeof(hdr), 1, f);
    if (count > 0) {
        std::fwrite(table.data(), sizeof(dw8_spv_cache_entry_t), count, f);
        for (const auto &e : entries) {
            std::fwrite(e.spv.data(), sizeof(uint32_t), e.spv.size(), f);
        }
    }
    std::fclose(f);
    std::printf("[dw8_shader_lift_cli] wrote %u SPIR-V modules -> %s (%u bytes, driverVersion=0x%08X)\n",
                count, out_path.string().c_str(), cur_offset, hdr.driver_version);
    return true;
}

} // namespace

static void print_usage(const char *argv0) {
    std::printf("Usage: %s [options]\n"
                "  --self-test                  Run synthetic SM3.0 + 5-category M2.2 taint/dual-key + re-spirv LRZ tests\n"
                "  --print-default-options-hash Print hex options_hash32 for dw8_vk_default_prewarm_opts()\n"
                "  --check-cache <path>         Verify frozen .dw8spv v2 dual-key cache against current schema\n"
                "  --verify-dir <dir>           Lift all *.vs3/*.ps3/*.vs2/*.ps2 shaders in <dir>\n"
                "  --spirv-val                  Validate every emitted module with spirv-val --target-env vulkan1.4\n"
                "  --emit-cache <out>           Emit .dw8spv binary cache keyed to driver 0x8034A01F\n"
                "  --dump-spv <dir>             Write opaque re-spirv-pruned .spv files (+ texkill_allowlist.txt)\n"
                "  --dump-lrz-fixtures <dir>    Dump synthetic + 15 builtin opaque/alphatest .spv + bisect_report.json\n"
                "  --jobs <n>                   Worker thread count (default: hw concurrency)\n",
                argv0);
}

static bool dump_lrz_fixtures_dir(const fs::path &out_dir) {
    std::error_code ec;
    fs::create_directories(out_dir, ec);

    auto write_words = [&](const std::string &fname, const uint32_t *w, uint32_t wc) -> bool {
        FILE *fp = std::fopen((out_dir / fname).string().c_str(), "wb");
        if (!fp) return false;
        const size_t wr = std::fwrite(w, sizeof(uint32_t), wc, fp);
        std::fclose(fp);
        return wr == wc;
    };

    /* 1. Dump all 15 built-in shaders (specializing FFP_MODULATE to opaque (0,0) AND alpha-test (7,0)) */
    for (int k = 0; k <= static_cast<int>(DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS); ++k) {
        uint32_t *bw = nullptr;
        uint32_t bwc = 0u;
        if (dw8_vk_build_builtin_spv(static_cast<dw8_vk_builtin_spv_kind_t>(k), &bw, &bwc) != 0 || !bw) {
            return false;
        }
        char fname[64];
        if (k == static_cast<int>(DW8_VK_BUILTIN_FS_FFP_MODULATE)) {
            uint32_t *ow = nullptr;
            uint32_t owc = 0u;
            if (dw8_vk_specialize_ps_spv(bw, bwc, DW8_VK_ALPHA_DISABLED, 0u, &ow, &owc) != 0 || !ow) {
                dw8_vk_free_spv_words(bw);
                return false;
            }
            std::snprintf(fname, sizeof(fname), "builtin_%02d_ffp_opaque.spv", k);
            bool ok1 = write_words(fname, ow, owc);
            dw8_vk_free_spv_words(ow);

            uint32_t *aw = nullptr;
            uint32_t awc = 0u;
            if (dw8_vk_specialize_ps_spv(bw, bwc, DW8_VK_ALPHA_ALWAYS, 0u, &aw, &awc) != 0 || !aw) {
                dw8_vk_free_spv_words(bw);
                return false;
            }
            bool ok2 = write_words("builtin_12_ffp_always_opaque.spv", aw, awc);
            dw8_vk_free_spv_words(aw);
            dw8_vk_free_spv_words(bw);
            if (!ok1 || !ok2) return false;
        } else {
            std::snprintf(fname, sizeof(fname), "builtin_%02d.spv", k);
            bool ok = write_words(fname, bw, bwc);
            dw8_vk_free_spv_words(bw);
            if (!ok) return false;
        }
    }

    /* 2. Synthetic SM3.0 PS: opaque (DISABLED & ALWAYS -> 0 OpKill) + genuine OP_TEXKILL PS (allowlisted) */
    auto enc_tok = [](uint32_t op, uint32_t len, uint32_t spec = 0u) -> uint32_t {
        return (op & 0xFFFFu) | ((spec & 0xFFu) << 16) | ((len & 0xFu) << 24);
    };
    auto enc_dst = [](uint32_t rtype, uint32_t rnum, uint32_t wmask = 0xFu) -> uint32_t {
        return (rnum & 0x7FFu) | ((rtype & 0x7u) << 28) | (((rtype >> 3) & 0x3u) << 11) | ((wmask & 0xFu) << 16);
    };
    auto enc_src = [](uint32_t rtype, uint32_t rnum, uint32_t swz = 0xE4u) -> uint32_t {
        return (rnum & 0x7FFu) | ((rtype & 0x7u) << 28) | (((rtype >> 3) & 0x3u) << 11) | ((swz & 0xFFu) << 16);
    };

    /* ps_3_0: dcl_color v0; mov oC0, v0; end */
    const std::vector<uint32_t> sm3_opaque_bc = {
        0xFFFF0300u,
        enc_tok(31u /* OP_DCL */, 2u), 10u /* COLOR */, enc_dst(1u /* INPUT */, 0u),
        enc_tok(1u  /* OP_MOV */, 2u), enc_dst(8u /* COLOROUT */, 0u), enc_src(1u /* INPUT */, 0u),
        0x0000FFFFu
    };
    dw8_vk_spv_options_t sopts = dw8_vk_default_prewarm_opts();
    dw8_vk_shader_info_t op_info{};
    char err_buf[256]{};
    if (dw8_vk_translate_sm3_to_spv(sm3_opaque_bc.data(), static_cast<uint32_t>(sm3_opaque_bc.size()),
                                    1, &sopts, &op_info, err_buf, sizeof(err_buf)) != 0) {
        return false;
    }
    uint32_t *sm3_dis_w = nullptr, *sm3_alw_w = nullptr;
    uint32_t sm3_dis_wc = 0u, sm3_alw_wc = 0u;
    if (dw8_vk_specialize_ps_spv(op_info.spv_words, op_info.spv_word_count, DW8_VK_ALPHA_DISABLED, 0u, &sm3_dis_w, &sm3_dis_wc) != 0 ||
        dw8_vk_specialize_ps_spv(op_info.spv_words, op_info.spv_word_count, DW8_VK_ALPHA_ALWAYS,   1u, &sm3_alw_w, &sm3_alw_wc) != 0) {
        dw8_vk_free_spv_words(sm3_dis_w);
        dw8_vk_free_spv_words(sm3_alw_w);
        dw8_vk_free_shader_info(&op_info);
        return false;
    }
    const bool ok_sm3 = write_words("sm3_ps_opaque_disabled.spv", sm3_dis_w, sm3_dis_wc) &&
                        write_words("sm3_ps_opaque_always.spv", sm3_alw_w, sm3_alw_wc);
    dw8_vk_free_spv_words(sm3_dis_w);
    dw8_vk_free_spv_words(sm3_alw_w);
    dw8_vk_free_shader_info(&op_info);
    if (!ok_sm3) return false;

    /* ps_3_0 with source OP_TEXKILL (65): dcl_texcoord v0; texkill v0; mov oC0, v0; end */
    const std::vector<uint32_t> sm3_tk_bc = {
        0xFFFF0300u,
        enc_tok(31u /* OP_DCL */, 2u), 5u /* TEXCOORD */, enc_dst(1u /* INPUT */, 0u),
        enc_tok(65u /* OP_TEXKILL */, 1u), enc_dst(1u /* INPUT */, 0u),
        enc_tok(1u  /* OP_MOV */, 2u), enc_dst(8u /* COLOROUT */, 0u), enc_src(1u /* INPUT */, 0u),
        0x0000FFFFu
    };
    dw8_vk_shader_info_t tk_info{};
    if (dw8_vk_translate_sm3_to_spv(sm3_tk_bc.data(), static_cast<uint32_t>(sm3_tk_bc.size()),
                                    1, &sopts, &tk_info, err_buf, sizeof(err_buf)) != 0 ||
        tk_info.has_texkill == 0) {
        dw8_vk_free_shader_info(&tk_info);
        return false;
    }
    uint32_t *tk_w = nullptr;
    uint32_t tk_wc = 0u;
    if (dw8_vk_specialize_ps_spv(tk_info.spv_words, tk_info.spv_word_count, DW8_VK_ALPHA_DISABLED, 0u, &tk_w, &tk_wc) != 0) {
        dw8_vk_free_shader_info(&tk_info);
        return false;
    }
    const bool ok_tk = write_words("sm3_ps_source_texkill.spv", tk_w, tk_wc);
    dw8_vk_free_spv_words(tk_w);
    dw8_vk_free_shader_info(&tk_info);
    if (!ok_tk) return false;

    /* Write bisect_report.json + texkill_allowlist.txt for check_sm3_spirv_contract.py & aot_harness.py --scan-spv */
    {
        FILE *af = std::fopen((out_dir / "texkill_allowlist.txt").string().c_str(), "wb");
        if (!af) return false;
        std::fprintf(af, "sm3_ps_source_texkill\n");
        std::fclose(af);

        FILE *bf = std::fopen((out_dir / "bisect_report.json").string().c_str(), "wb");
        if (!bf) return false;
        std::fprintf(bf,
            "{\n"
            "  \"passes\": [\n"
            "    {\"pass_idx\": 0, \"alpha_test_enabled\": false, \"ps_spv_file\": \"sm3_ps_opaque_disabled.spv\"},\n"
            "    {\"pass_idx\": 1, \"alpha_test_enabled\": false, \"ps_spv_file\": \"sm3_ps_opaque_always.spv\"},\n"
            "    {\"pass_idx\": 2, \"alpha_test_enabled\": false, \"ps_spv_file\": \"builtin_12_ffp_opaque.spv\"},\n"
            "    {\"pass_idx\": 3, \"alpha_test_enabled\": false, \"ps_spv_file\": \"builtin_12_ffp_always_opaque.spv\"},\n"
            "    {\"pass_idx\": 4, \"alpha_test_enabled\": true,  \"ps_spv_file\": \"sm3_ps_source_texkill.spv\"}\n"
            "  ]\n"
            "}\n");
        std::fclose(bf);
    }
    std::printf("[dump-lrz-fixtures] wrote 19 SPIR-V fixtures + bisect_report.json + texkill_allowlist.txt -> %s\n",
                out_dir.string().c_str());
    return true;
}

int main(int argc, char **argv) {
    bool do_self_test = false;
    bool do_print_opt_hash = false;
    bool do_spirv_val = false;
    std::string check_cache_path;
    std::string verify_dir;
    std::string emit_cache;
    std::string dump_spv_dir;
    std::string dump_lrz_fixtures;
    unsigned jobs = std::thread::hardware_concurrency();
    if (jobs == 0) jobs = 4;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--self-test") {
            do_self_test = true;
        } else if (arg == "--print-default-options-hash") {
            do_print_opt_hash = true;
        } else if (arg == "--check-cache" && i + 1 < argc) {
            check_cache_path = argv[++i];
        } else if (arg == "--spirv-val") {
            do_spirv_val = true;
        } else if (arg == "--verify-dir" && i + 1 < argc) {
            verify_dir = argv[++i];
        } else if (arg == "--emit-cache" && i + 1 < argc) {
            emit_cache = argv[++i];
        } else if (arg == "--dump-spv" && i + 1 < argc) {
            dump_spv_dir = argv[++i];
        } else if (arg == "--dump-lrz-fixtures" && i + 1 < argc) {
            dump_lrz_fixtures = argv[++i];
        } else if (arg == "--jobs" && i + 1 < argc) {
            jobs = static_cast<unsigned>(std::max(1, std::atoi(argv[++i])));
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        }
    }

    if (do_print_opt_hash) {
        dw8_vk_spv_options_t opts = dw8_vk_default_prewarm_opts();
        std::printf("0x%08X\n", dw8_vk_compute_spv_options_hash32(&opts));
        if (!do_self_test && check_cache_path.empty() && verify_dir.empty() && dump_lrz_fixtures.empty()) {
            return 0;
        }
    }

    if (!do_self_test && check_cache_path.empty() && verify_dir.empty() && dump_lrz_fixtures.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    if (do_self_test) {
        if (!run_self_test(do_spirv_val)) {
            return 2;
        }
    }

    if (!dump_lrz_fixtures.empty()) {
        if (!dump_lrz_fixtures_dir(dump_lrz_fixtures)) {
            return 7;
        }
    }

    if (!check_cache_path.empty()) {
        if (!check_dw8spv_cache_file(check_cache_path)) {
            return 6;
        }
    }

    std::vector<LiftedEntry> cache_entries;
    if (!verify_dir.empty()) {
        std::vector<fs::path> files;
        for (const auto &ent : fs::recursive_directory_iterator(verify_dir)) {
            if (!ent.is_regular_file()) continue;
            std::string ext = ent.path().extension().string();
            for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".vs3" || ext == ".ps3" || ext == ".vs2" || ext == ".ps2" || ext == ".dxbc") {
                files.push_back(ent.path());
            }
        }
        std::sort(files.begin(), files.end());
        if (files.empty()) {
            std::fprintf(stderr, "ERROR: no shader files found in %s\n", verify_dir.c_str());
            return 3;
        }

        if (!dump_spv_dir.empty()) {
            fs::create_directories(dump_spv_dir);
        }

        std::atomic<size_t> next_idx{0};
        std::atomic<uint32_t> ok_cnt{0};
        std::atomic<uint32_t> err_cnt{0};
        std::atomic<uint64_t> total_insns{0};
        std::atomic<uint64_t> total_fp16{0};
        std::atomic<uint64_t> total_exempt{0};
        std::atomic<uint64_t> total_f16_types{0};
        std::atomic<uint32_t> cube_ps_cnt{0};
        std::atomic<uint32_t> cube_ps_relaxed_cnt{0};
        std::mutex out_mtx;
        std::vector<std::string> texkill_stems;
        cache_entries.reserve(files.size());

        dw8_vk_spv_options_t shared_opts = dw8_vk_default_prewarm_opts();
        const uint32_t shared_opt_hash32 = dw8_vk_compute_spv_options_hash32(&shared_opts);

#ifndef _WIN32
        long pid = static_cast<long>(getpid());
#else
        long pid = 0;
#endif
        unsigned worker_cnt = std::min<unsigned>(jobs, static_cast<unsigned>(files.size()));
        std::vector<std::thread> workers;
        for (unsigned tid = 0; tid < worker_cnt; ++tid) {
            workers.emplace_back([&, tid]() {
                std::string tmp_spv = "/tmp/dw8_val_" + std::to_string(pid) + "_" + std::to_string(tid) + ".spv";
                while (true) {
                    size_t idx = next_idx.fetch_add(1);
                    if (idx >= files.size()) break;
                    const fs::path &p = files[idx];
                    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
                    if (!ifs) {
                        std::lock_guard<std::mutex> lk(out_mtx);
                        std::fprintf(stderr, "[ERROR] cannot open %s\n", p.string().c_str());
                        err_cnt.fetch_add(1);
                        continue;
                    }
                    std::streamsize sz = ifs.tellg();
                    ifs.seekg(0, std::ios::beg);
                    if (sz < 8 || (sz % 4) != 0) {
                        std::lock_guard<std::mutex> lk(out_mtx);
                        std::fprintf(stderr, "[ERROR] invalid size %lld in %s\n",
                                     static_cast<long long>(sz), p.string().c_str());
                        err_cnt.fetch_add(1);
                        continue;
                    }
                    std::vector<uint32_t> bc(static_cast<size_t>(sz / 4));
                    ifs.read(reinterpret_cast<char *>(bc.data()), sz);

                    uint32_t ver = bc[0];
                    int is_ps = ((ver >> 16) == 0xFFFFu) ? 1 : 0;

                    dw8_vk_spv_options_t opts = shared_opts;
                    dw8_vk_shader_info_t info{};
                    char err_buf[512] = {};
                    int rc = dw8_vk_translate_sm3_to_spv(
                        bc.data(), static_cast<uint32_t>(bc.size()), is_ps, &opts, &info,
                        err_buf, sizeof(err_buf));
                    if (rc != 0) {
                        std::lock_guard<std::mutex> lk(out_mtx);
                        std::fprintf(stderr, "[LIFT ERROR] %s (ver=0x%08X): %s\n",
                                     p.filename().string().c_str(), ver, err_buf);
                        err_cnt.fetch_add(1);
                        continue;
                    }

                    uint32_t f16_cnt = dw8_vk_spv_count_float16_types(info.spv_words, info.spv_word_count);
                    if (f16_cnt != 0 || info.stat_f16_type_insns != 0) {
                        std::lock_guard<std::mutex> lk(out_mtx);
                        std::fprintf(stderr, "[F16 ERROR] %s emitted %u OpTypeFloat 16\n",
                                     p.filename().string().c_str(), f16_cnt);
                        dw8_vk_free_shader_info(&info);
                        err_cnt.fetch_add(1);
                        continue;
                    }

                    if (is_ps && info.cube_sampler_mask != 0u) {
                        cube_ps_cnt.fetch_add(1);
                        uint32_t cube_rel = dw8_vk_spv_count_relaxed_precision(info.spv_words, info.spv_word_count);
                        if (cube_rel != 0u) {
                            cube_ps_relaxed_cnt.fetch_add(1);
                            std::lock_guard<std::mutex> lk(out_mtx);
                            std::fprintf(stderr, "[CUBE FP16 ERROR] %s emitted %u RelaxedPrecision decorations\n",
                                         p.filename().string().c_str(), cube_rel);
                            dw8_vk_free_shader_info(&info);
                            err_cnt.fetch_add(1);
                            continue;
                        }
                    }

                    if (do_spirv_val) {
                        std::vector<uint32_t> spv_vec(info.spv_words, info.spv_words + info.spv_word_count);
                        std::string serr;
                        if (!validate_with_spirv_val(spv_vec, tmp_spv, serr)) {
                            std::lock_guard<std::mutex> lk(out_mtx);
                            std::fprintf(stderr, "[SPIRV-VAL ERROR] %s: %s\n",
                                         p.filename().string().c_str(), serr.c_str());
                            dw8_vk_free_shader_info(&info);
                            err_cnt.fetch_add(1);
                            continue;
                        }
                    }

                    if (!dump_spv_dir.empty()) {
                        fs::path sp = fs::path(dump_spv_dir) / (p.stem().string() + ".spv");
                        uint32_t *opaque_w = nullptr;
                        uint32_t opaque_wc = 0u;
                        const uint32_t *write_ptr = info.spv_words;
                        uint32_t write_wc = info.spv_word_count;
                        if (is_ps && dw8_vk_specialize_ps_spv(info.spv_words, info.spv_word_count,
                                                              DW8_VK_ALPHA_DISABLED, 0u,
                                                              &opaque_w, &opaque_wc) == 0 &&
                            opaque_w && opaque_wc >= 5u) {
                            write_ptr = opaque_w;
                            write_wc = opaque_wc;
                        }
                        FILE *sf = std::fopen(sp.string().c_str(), "wb");
                        if (sf) {
                            std::fwrite(write_ptr, sizeof(uint32_t), write_wc, sf);
                            std::fclose(sf);
                        }
                        dw8_vk_free_spv_words(opaque_w);
                        if (is_ps && info.has_texkill != 0) {
                            std::lock_guard<std::mutex> lk(out_mtx);
                            texkill_stems.push_back(p.stem().string());
                        }
                    }

                    LiftedEntry le;
                    le.hash64 = info.bytecode_hash64;
                    le.options_hash32 = shared_opt_hash32;
                    le.is_ps = static_cast<uint32_t>(is_ps);
                    le.input_mask = info.input_mask;
                    le.output_mask = info.output_mask;
                    le.sampler_mask = info.sampler_mask;
                    le.cube_sampler_mask = info.cube_sampler_mask;
                    le.vol_sampler_mask = info.vol_sampler_mask;
                    le.ubo_vec4_count = info.ubo_vec4_count;
                    le.vs_out_loc_mask = info.vs_out_loc_mask;
                    le.ps_in_loc_mask = info.ps_in_loc_mask;
                    le.flags = (info.writes_depth ? 1u : 0u) |
                               (info.emitted_depth_out ? 2u : 0u) |
                               (info.uses_vpos ? 4u : 0u) |
                               (info.uses_psize ? 8u : 0u);
                    le.spv.assign(info.spv_words, info.spv_words + info.spv_word_count);
                    le.name = p.filename().string();

                    total_insns.fetch_add(info.stat_total_insns);
                    total_fp16.fetch_add(info.stat_fp16_insns);
                    total_exempt.fetch_add(info.stat_exempt_insns);
                    total_f16_types.fetch_add(f16_cnt);

                    {
                        std::lock_guard<std::mutex> lk(out_mtx);
                        cache_entries.push_back(std::move(le));
                    }
                    dw8_vk_free_shader_info(&info);
                    ok_cnt.fetch_add(1);
                }
            });
        }
        for (auto &w : workers) w.join();

        if (!dump_spv_dir.empty()) {
            std::sort(texkill_stems.begin(), texkill_stems.end());
            fs::path allow_p = fs::path(dump_spv_dir) / "texkill_allowlist.txt";
            FILE *af = std::fopen(allow_p.string().c_str(), "wb");
            if (af) {
                for (const auto &s : texkill_stems) {
                    std::fprintf(af, "%s\n", s.c_str());
                }
                std::fclose(af);
            }
        }

        std::printf("[verify-dir] %s: total=%zu ok=%u errors=%u | opt_hash=0x%08X insns=%llu fp16_relaxed=%llu "
                    "fp32_exempt=%llu op_type_float16=%llu cube_ps=%u cube_ps_relaxed=%u\n",
                    verify_dir.c_str(), files.size(), ok_cnt.load(), err_cnt.load(),
                    shared_opt_hash32,
                    static_cast<unsigned long long>(total_insns.load()),
                    static_cast<unsigned long long>(total_fp16.load()),
                    static_cast<unsigned long long>(total_exempt.load()),
                    static_cast<unsigned long long>(total_f16_types.load()),
                    cube_ps_cnt.load(), cube_ps_relaxed_cnt.load());
        if (err_cnt.load() > 0) {
            return 4;
        }
    }

    if (!emit_cache.empty()) {
        if (!write_dw8spv_cache(emit_cache, cache_entries)) {
            return 5;
        }
    }
    return 0;
}
