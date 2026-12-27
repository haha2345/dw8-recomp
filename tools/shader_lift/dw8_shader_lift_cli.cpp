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
    std::string tmp_spv = "/tmp/dw8_selftest_" + std::to_string(pid) + ".spv";

    for (int k = DW8_VK_BUILTIN_VS_PASSTHRU_RHW; k <= DW8_VK_BUILTIN_FS_SGSR2_UPSCALE; ++k) {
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

    // Verify sim_quantize_fp16=1 emits OpQuantizeToF16 with zero OpTypeFloat 16 and valid Vulkan 1.4 SPIR-V
    dw8_vk_spv_options_t qopts{};
    qopts.ps_allowed_loc_mask = 0xFFFFu;
    qopts.depth_sampler_mask = (1u << 1);
    qopts.sim_quantize_fp16 = 1;
    dw8_vk_shader_info_t ps_q16{};
    if (dw8_vk_translate_sm3_to_spv(ps.data(), static_cast<uint32_t>(ps.size()), 1, &qopts, &ps_q16,
                                    err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[self-test] FAIL PS sim_quantize_fp16 translate: %s\n", err_buf);
        return false;
    }
    uint32_t q_f16_types = dw8_vk_spv_count_float16_types(ps_q16.spv_words, ps_q16.spv_word_count);
    uint32_t q_cnt = dw8_vk_spv_count_quantize_f16(ps_q16.spv_words, ps_q16.spv_word_count);
    if (q_f16_types != 0u || q_cnt == 0u) {
        std::fprintf(stderr, "[self-test] FAIL sim_quantize_fp16 expected f16_types=0 & quantize>0 (got %u, %u)\n",
                     q_f16_types, q_cnt);
        dw8_vk_free_shader_info(&ps_q16);
        return false;
    }
    if (do_spirv_val) {
        std::vector<uint32_t> v(ps_q16.spv_words, ps_q16.spv_words + ps_q16.spv_word_count);
        std::string serr;
        if (!validate_with_spirv_val(v, tmp_spv, serr)) {
            std::fprintf(stderr, "[self-test] FAIL spirv-val PS sim_quantize_fp16: %s\n", serr.c_str());
            dw8_vk_free_shader_info(&ps_q16);
            return false;
        }
    }
    std::printf("[self-test] sim_quantize_fp16 emitted %u OpQuantizeToF16 ops (OpTypeFloat 16 == 0)\n", q_cnt);
    dw8_vk_free_shader_info(&ps_q16);

    std::printf("[self-test] PASS (all 12 builtins + VS/PS SM3.0 + FP16 taint exemptions + OpQuantizeToF16 + zero OpTypeFloat 16)\n");
    return true;
}

static bool write_dw8spv_cache(const fs::path &out_path, std::vector<LiftedEntry> &entries) {
    if (out_path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_path.parent_path(), ec);
    }
    std::sort(entries.begin(), entries.end(), [](const LiftedEntry &a, const LiftedEntry &b) {
        if (a.hash64 != b.hash64) return a.hash64 < b.hash64;
        return a.is_ps < b.is_ps;
    });

    const uint32_t count = static_cast<uint32_t>(entries.size());
    const uint32_t header_bytes = sizeof(dw8_spv_cache_header_t);
    const uint32_t table_bytes = count * sizeof(dw8_spv_cache_entry_t);
    uint32_t cur_offset = header_bytes + table_bytes;

    std::vector<dw8_spv_cache_entry_t> table(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto &e = entries[i];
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
                "  --self-test              Run synthetic SM3.0 + builtin validation tests\n"
                "  --verify-dir <dir>       Lift all *.vs3/*.ps3/*.vs2/*.ps2 shaders in <dir>\n"
                "  --spirv-val              Validate every emitted module with spirv-val --target-env vulkan1.4\n"
                "  --sim-quantize-fp16      Emit OpQuantizeToF16 on RelaxedPrecision values (PC FP16 sim)\n"
                "  --emit-cache <out>       Emit .dw8spv binary cache keyed to driver 0x8034A01F\n"
                "  --dump-spv <dir>         Optionally write individual .spv files\n"
                "  --jobs <n>               Worker thread count (default: hw concurrency)\n",
                argv0);
}

int main(int argc, char **argv) {
    bool do_self_test = false;
    bool do_spirv_val = false;
    bool do_sim_quantize_fp16 = false;
    std::string verify_dir;
    std::string emit_cache;
    std::string dump_spv_dir;
    unsigned jobs = std::thread::hardware_concurrency();
    if (jobs == 0) jobs = 4;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--self-test") {
            do_self_test = true;
        } else if (arg == "--spirv-val") {
            do_spirv_val = true;
        } else if (arg == "--sim-quantize-fp16") {
            do_sim_quantize_fp16 = true;
        } else if (arg == "--verify-dir" && i + 1 < argc) {
            verify_dir = argv[++i];
        } else if (arg == "--emit-cache" && i + 1 < argc) {
            emit_cache = argv[++i];
        } else if (arg == "--dump-spv" && i + 1 < argc) {
            dump_spv_dir = argv[++i];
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

    if (!do_self_test && verify_dir.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    if (do_self_test) {
        if (!run_self_test(do_spirv_val)) {
            return 2;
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
        std::mutex out_mtx;
        cache_entries.reserve(files.size());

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

                    dw8_vk_spv_options_t opts{};
                    opts.ps_allowed_loc_mask = 0xFFFFu;
                    opts.sim_quantize_fp16 = do_sim_quantize_fp16 ? 1u : 0u;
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
                        FILE *sf = std::fopen(sp.string().c_str(), "wb");
                        if (sf) {
                            std::fwrite(info.spv_words, sizeof(uint32_t), info.spv_word_count, sf);
                            std::fclose(sf);
                        }
                    }

                    LiftedEntry le;
                    le.hash64 = info.bytecode_hash64;
                    le.options_hash32 = do_sim_quantize_fp16 ? 0x100u : 0u;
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

        std::printf("[verify-dir] %s: total=%zu ok=%u errors=%u | insns=%llu fp16_relaxed=%llu "
                    "fp32_exempt=%llu op_type_float16=%llu\n",
                    verify_dir.c_str(), files.size(), ok_cnt.load(), err_cnt.load(),
                    static_cast<unsigned long long>(total_insns.load()),
                    static_cast<unsigned long long>(total_fp16.load()),
                    static_cast<unsigned long long>(total_exempt.load()),
                    static_cast<unsigned long long>(total_f16_types.load()));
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
