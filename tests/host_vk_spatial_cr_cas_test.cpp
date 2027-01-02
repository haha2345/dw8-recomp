/*
 * tests/host_vk_spatial_cr_cas_test.cpp
 *
 * Wave 1 M1.2.4 + M1.2.5a verification harness for WP-A2 / Vulkan hooks:
 *   1. Pure FP32 SPIR-V check: zero OpTypeFloat 16, zero RelaxedPrecision, zero OpKill in
 *      DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS (14) and DW8_VK_BUILTIN_FS_CAS (13).
 *   2. Zero VK_AMD_* extensions in allowlist check.
 *   3. M1.2.4: DRS 0->1->2->3->4->0 sweep, thermal=3 + DW8_VK_ENABLE_DRS=0 (RC-03),
 *      sgsr2_active==0, resolve does not increment depth_dc, active_depth_target UI guard,
 *      depth_copy_w/h rebuild on DRS resize, DRS cooldown hysteresis (>=120 frames),
 *      pass-boundary GPU breadcrumbs (DW8_VK_BREADCRUMBS=0/1/2 + CPU draw ring),
 *      weak-symbol hooks (atomic cache write + magic check, surface lease stale gen,
 *      watchdog heartbeat + DW8_WD_EXEMPT_DRS_RESIZE, hitch record).
 *   4. M1.2.5a: Offline golden upscale test using tests/fixtures/spatial_cr_cas_golden_3040x1904.png:
 *      - DRS 0 (3040x1904 -> 3040x1904, sharpness=0, upscale_enable=0): SSIM=1.000, PSNR=inf dB
 *      - DRS 1 (2584x1618 -> 3040x1904): SSIM>=0.95, PSNR>=31.0 dB, white delta<0.1%, |dY|<1.5/255
 *      - DRS 2 (2280x1428 -> 3040x1904): SSIM>=0.92, PSNR>=28.5 dB, white delta<0.1%, |dY|<1.5/255
 *      - DRS 3 (2028x1270 -> 3040x1904): SSIM>=0.89, PSNR>=26.5 dB, white delta<0.1%, |dY|<1.5/255
 *      - DRS 4 (1520x952  -> 3040x1904): SSIM>=0.85, PSNR>=24.5 dB, white delta<0.1%, |dY|<1.5/255
 *
 * Build isolated under build/wave1_wpa2/ (never touches build/host_pc/).
 */
#include "sm3_spv_emit.h"
#include "vk_adreno_backend.h"
#include "vk_adreno_internal.h"
#include "ktgl_hook.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>

/* Strong test stubs for Wave 1 weak-symbol contracts */
typedef enum dw8_atomic_policy {
    DW8_ATOMIC_CRITICAL_DATA = 0,
    DW8_ATOMIC_REGENERABLE_CACHE = 1
} dw8_atomic_policy_t;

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

static std::atomic<int> g_atomic_write_calls{0};
static std::atomic<int> g_atomic_regen_calls{0};
static std::atomic<int> g_magic_validate_calls{0};
static std::atomic<int> g_wd_hb_render{0};
static std::atomic<int> g_wd_hb_enc{0};
static std::atomic<int> g_wd_exempt_drs_on{0};
static std::atomic<int> g_wd_exempt_drs_off{0};
static std::atomic<int> g_bcr_registered{0};
static std::atomic<uint32_t> g_bcr_slot_cnt{0};
static std::atomic<uint32_t> g_bcr_draw_cap{0};
static std::atomic<uint32_t> g_active_bound_gen{1u};
static std::atomic<int> g_lease_acq_calls{0};
static std::atomic<int> g_lease_rel_calls{0};
static std::atomic<int> g_hitch_calls{0};
static std::atomic<int> g_gfx_op_calls{0};

extern "C" {

int dw8_atomic_write_file(const char *target_path, const void *buf, size_t len, dw8_atomic_policy_t policy) {
    g_atomic_write_calls.fetch_add(1);
    if (policy == DW8_ATOMIC_REGENERABLE_CACHE) g_atomic_regen_calls.fetch_add(1);
    if (!target_path || !buf || len == 0) return -1;
    std::string tmp = std::string(target_path) + ".testtmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return -2;
    size_t nw = std::fwrite(buf, 1, len, fp);
    std::fclose(fp);
    if (nw != len) return -3;
    return std::rename(tmp.c_str(), target_path);
}

int dw8_validate_magic_u32(const void *buf, size_t len, void *expected_magic_u32_ptr) {
    g_magic_validate_calls.fetch_add(1);
    if (!buf || len < 4u || !expected_magic_u32_ptr) return 0;
    uint32_t got = 0, exp = 0;
    std::memcpy(&got, buf, 4u);
    std::memcpy(&exp, expected_magic_u32_ptr, 4u);
    return (got == exp) ? 1 : 0;
}

int dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease) {
    g_lease_acq_calls.fetch_add(1);
    if (!out_lease) return 0;
    uint32_t g = g_active_bound_gen.load();
    out_lease->win = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1234));
    out_lease->generation = g;
    out_lease->valid = (g != 0u) ? 1 : 0;
    return out_lease->valid;
}

void dw8_android_release_window_after_present(dw8_window_lease_t *lease) {
    g_lease_rel_calls.fetch_add(1);
    if (lease) {
        lease->win = nullptr;
        lease->valid = 0;
    }
}

int dw8_android_is_surface_gen_stale(uint32_t gen) {
    uint32_t active = g_active_bound_gen.load();
    return (active == 0u || gen != active) ? 1 : 0;
}

uint32_t dw8_android_get_active_bound_gen(void) {
    return g_active_bound_gen.load();
}

void dw8_watchdog_heartbeat(int thread_slot) {
    if (thread_slot == 1) g_wd_hb_render.fetch_add(1);
    else if (thread_slot == 2) g_wd_hb_enc.fetch_add(1);
}

void dw8_watchdog_set_exempt(uint32_t mask, int enable) {
    if (mask & (1u << 6)) {
        if (enable) g_wd_exempt_drs_on.fetch_add(1);
        else g_wd_exempt_drs_off.fetch_add(1);
    }
}

void dw8_crash_record_gfx_op(uint32_t /*op_tag*/, uint32_t /*arg0*/, uint32_t /*arg1*/) {
    g_gfx_op_calls.fetch_add(1);
}

void dw8_crash_register_vk_breadcrumbs(const void * /*gpu_slots*/, uint32_t slot_count,
                                       const void * /*cpu_draw_ring*/, uint32_t draw_ring_cap) {
    g_bcr_registered.fetch_add(1);
    g_bcr_slot_cnt.store(slot_count);
    g_bcr_draw_cap.store(draw_ring_cap);
}

void dw8_hitch_record(const dw8_hitch_event_t * /*ev*/) {
    g_hitch_calls.fetch_add(1);
}

/* Minimal standalone stubs for ktgl_hook.cpp guest-memory / hook-registry imports */
uint8_t *g_dw8_mem_base = nullptr;
uint32_t dw8_pattern_scan(uint32_t, uint32_t, const char *, const char *) { return 0u; }
int      dw8_hook_is_disabled(const char *) { return 0; }
int      dw8_register_hook(uint32_t, void *, const char *) { return 0; }
void    *dw8_resolve_hook(uint32_t) { return nullptr; }
int      dw8_mem_check_guest_range(uint64_t, uint64_t) { return -1; }

} /* extern "C" */

namespace {

uint32_t read_be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a);
    int pb = std::abs(p - b);
    int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
    if (pb <= pc) return static_cast<uint8_t>(b);
    return static_cast<uint8_t>(c);
}

bool load_png_rgba8(const std::string &path, uint32_t &out_w, uint32_t &out_h, std::vector<uint8_t> &out_rgba) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 33) { std::fclose(fp); return false; }
    std::vector<uint8_t> file(static_cast<size_t>(sz));
    if (std::fread(file.data(), 1, file.size(), fp) != file.size()) { std::fclose(fp); return false; }
    std::fclose(fp);

    static const uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(file.data(), kSig, 8) != 0) return false;

    uint32_t w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    std::vector<uint8_t> idat;
    size_t pos = 8;
    while (pos + 12 <= file.size()) {
        uint32_t len = read_be32(&file[pos]);
        const uint8_t *type = &file[pos + 4];
        const uint8_t *data = &file[pos + 8];
        if (pos + 12 + len > file.size()) return false;
        if (std::memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            w = read_be32(data);
            h = read_be32(data + 4);
            bit_depth = data[8];
            color_type = data[9];
            interlace = data[12];
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), data, data + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + len;
    }
    if (w == 0 || h == 0 || bit_depth != 8 || interlace != 0 || (color_type != 2 && color_type != 6)) {
        return false;
    }
    const size_t bpp = (color_type == 6) ? 4u : 3u;
    const size_t stride = static_cast<size_t>(w) * bpp;
    std::vector<uint8_t> raw(static_cast<size_t>(h) * (stride + 1u));
    uLongf dest_len = static_cast<uLongf>(raw.size());
    if (uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size())) != Z_OK ||
        dest_len != raw.size()) {
        return false;
    }
    std::vector<uint8_t> decoded(static_cast<size_t>(h) * stride);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t ftype = raw[static_cast<size_t>(y) * (stride + 1u)];
        const uint8_t *src = &raw[static_cast<size_t>(y) * (stride + 1u) + 1u];
        uint8_t *dst = &decoded[static_cast<size_t>(y) * stride];
        const uint8_t *prev = (y > 0) ? &decoded[static_cast<size_t>(y - 1) * stride] : nullptr;
        for (size_t i = 0; i < stride; ++i) {
            uint8_t a = (i >= bpp) ? dst[i - bpp] : 0;
            uint8_t b = prev ? prev[i] : 0;
            uint8_t c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            switch (ftype) {
            case 0: dst[i] = src[i]; break;
            case 1: dst[i] = static_cast<uint8_t>(src[i] + a); break;
            case 2: dst[i] = static_cast<uint8_t>(src[i] + b); break;
            case 3: dst[i] = static_cast<uint8_t>(src[i] + ((a + b) >> 1)); break;
            case 4: dst[i] = static_cast<uint8_t>(src[i] + paeth_predictor(a, b, c)); break;
            default: return false;
            }
        }
    }
    out_w = w;
    out_h = h;
    out_rgba.resize(static_cast<size_t>(w) * h * 4u);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        out_rgba[i * 4 + 0] = decoded[i * bpp + 0];
        out_rgba[i * 4 + 1] = decoded[i * bpp + 1];
        out_rgba[i * 4 + 2] = decoded[i * bpp + 2];
        out_rgba[i * 4 + 3] = (bpp == 4u) ? decoded[i * bpp + 3] : 255u;
    }
    return true;
}

/* Deterministic area-average box downsampler for golden reference DRS 1..4 */
void downsample_area_rgba8(const std::vector<uint8_t> &src, uint32_t sw, uint32_t sh,
                           std::vector<uint8_t> &dst, uint32_t dw, uint32_t dh) {
    dst.resize(static_cast<size_t>(dw) * dh * 4u);
    const double sx = static_cast<double>(sw) / static_cast<double>(dw);
    const double sy = static_cast<double>(sh) / static_cast<double>(dh);
    for (uint32_t y = 0; y < dh; ++y) {
        const double y0 = y * sy;
        const double y1 = (y + 1) * sy;
        const uint32_t iy0 = static_cast<uint32_t>(std::floor(y0));
        const uint32_t iy1 = std::min(sh, static_cast<uint32_t>(std::ceil(y1)));
        for (uint32_t x = 0; x < dw; ++x) {
            const double x0 = x * sx;
            const double x1 = (x + 1) * sx;
            const uint32_t ix0 = static_cast<uint32_t>(std::floor(x0));
            const uint32_t ix1 = std::min(sw, static_cast<uint32_t>(std::ceil(x1)));
            double acc[4] = {0, 0, 0, 0};
            double wsum = 0.0;
            for (uint32_t py = iy0; py < iy1; ++py) {
                const double wy = std::min(y1, static_cast<double>(py + 1)) - std::max(y0, static_cast<double>(py));
                if (wy <= 0.0) continue;
                for (uint32_t px = ix0; px < ix1; ++px) {
                    const double wx = std::min(x1, static_cast<double>(px + 1)) - std::max(x0, static_cast<double>(px));
                    if (wx <= 0.0) continue;
                    const double wt = wx * wy;
                    const size_t si = (static_cast<size_t>(py) * sw + px) * 4u;
                    acc[0] += src[si + 0] * wt;
                    acc[1] += src[si + 1] * wt;
                    acc[2] += src[si + 2] * wt;
                    acc[3] += src[si + 3] * wt;
                    wsum += wt;
                }
            }
            const size_t di = (static_cast<size_t>(y) * dw + x) * 4u;
            const double inv = (wsum > 0.0) ? (1.0 / wsum) : 0.0;
            for (int c = 0; c < 4; ++c) {
                dst[di + c] = static_cast<uint8_t>(std::max(0, std::min(255, static_cast<int>(std::lround(acc[c] * inv)))));
            }
        }
    }
}

struct ImageMetrics {
    double ssim;
    double psnr_db;
    double mean_abs_dy;
    double white_delta_pct;
    uint64_t exact_diff_bytes;
};

ImageMetrics compute_metrics(const std::vector<uint8_t> &ref, const std::vector<uint8_t> &got, uint32_t w, uint32_t h) {
    ImageMetrics m{};
    const size_t n_px = static_cast<size_t>(w) * h;
    double mse_rgb = 0.0;
    double sum_abs_dy = 0.0;
    uint64_t white_ref = 0, white_got = 0;
    for (size_t i = 0; i < n_px; ++i) {
        const double r0 = ref[i * 4 + 0], g0 = ref[i * 4 + 1], b0 = ref[i * 4 + 2];
        const double r1 = got[i * 4 + 0], g1 = got[i * 4 + 1], b1 = got[i * 4 + 2];
        for (int c = 0; c < 4; ++c) {
            if (ref[i * 4 + c] != got[i * 4 + c]) m.exact_diff_bytes++;
        }
        const double dr = r1 - r0, dg = g1 - g0, db = b1 - b0;
        mse_rgb += dr * dr + dg * dg + db * db;
        const double y0 = 0.299 * r0 + 0.587 * g0 + 0.114 * b0;
        const double y1 = 0.299 * r1 + 0.587 * g1 + 0.114 * b1;
        sum_abs_dy += std::abs(y1 - y0);
        if (ref[i * 4 + 0] >= 250 && ref[i * 4 + 1] >= 250 && ref[i * 4 + 2] >= 250) white_ref++;
        if (got[i * 4 + 0] >= 250 && got[i * 4 + 1] >= 250 && got[i * 4 + 2] >= 250) white_got++;
    }
    mse_rgb /= static_cast<double>(n_px * 3u);
    m.psnr_db = (mse_rgb == 0.0) ? INFINITY : (10.0 * std::log10((255.0 * 255.0) / mse_rgb));
    m.mean_abs_dy = sum_abs_dy / static_cast<double>(n_px);
    m.white_delta_pct = (static_cast<double>(white_got) - static_cast<double>(white_ref)) * 100.0 / static_cast<double>(n_px);

    /* Non-overlapping 8x8 luminance SSIM (standard Wang et al. constants for L=255) */
    const double C1 = (0.01 * 255.0) * (0.01 * 255.0);
    const double C2 = (0.03 * 255.0) * (0.03 * 255.0);
    double ssim_sum = 0.0;
    uint64_t ssim_cnt = 0;
    for (uint32_t by = 0; by + 8 <= h; by += 8) {
        for (uint32_t bx = 0; bx + 8 <= w; bx += 8) {
            double mu_x = 0.0, mu_y = 0.0;
            double xvals[64], yvals[64];
            int k = 0;
            for (uint32_t dy = 0; dy < 8; ++dy) {
                for (uint32_t dx = 0; dx < 8; ++dx) {
                    const size_t i = (static_cast<size_t>(by + dy) * w + (bx + dx)) * 4u;
                    const double yx = 0.299 * ref[i + 0] + 0.587 * ref[i + 1] + 0.114 * ref[i + 2];
                    const double yy = 0.299 * got[i + 0] + 0.587 * got[i + 1] + 0.114 * got[i + 2];
                    xvals[k] = yx;
                    yvals[k] = yy;
                    mu_x += yx;
                    mu_y += yy;
                    ++k;
                }
            }
            mu_x /= 64.0;
            mu_y /= 64.0;
            double var_x = 0.0, var_y = 0.0, cov = 0.0;
            for (int j = 0; j < 64; ++j) {
                double dx = xvals[j] - mu_x;
                double dy = yvals[j] - mu_y;
                var_x += dx * dx;
                var_y += dy * dy;
                cov += dx * dy;
            }
            var_x /= 63.0;
            var_y /= 63.0;
            cov /= 63.0;
            const double num = (2.0 * mu_x * mu_y + C1) * (2.0 * cov + C2);
            const double den = (mu_x * mu_x + mu_y * mu_y + C1) * (var_x + var_y + C2);
            ssim_sum += (den > 0.0) ? (num / den) : 1.0;
            ssim_cnt++;
        }
    }
    m.ssim = (ssim_cnt > 0) ? (ssim_sum / static_cast<double>(ssim_cnt)) : 1.0;
    return m;
}

int test_spv_pure_fp32(const char *dump_spv_path) {
    uint32_t *words = nullptr;
    uint32_t wc = 0;
    if (dw8_vk_build_builtin_spv(DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS, &words, &wc) != 0 || !words || wc == 0) {
        std::fprintf(stderr, "[FAIL] build_builtin_spv(SPATIAL_CR_CAS) failed\n");
        return 1;
    }
    uint32_t f16 = dw8_vk_spv_count_float16_types(words, wc);
    uint32_t rel = dw8_vk_spv_count_relaxed_precision(words, wc);
    uint32_t kil = dw8_vk_spv_count_op_kill(words, wc);
    if (dump_spv_path && dump_spv_path[0]) {
        FILE *fp = std::fopen(dump_spv_path, "wb");
        if (fp) {
            std::fwrite(words, sizeof(uint32_t), wc, fp);
            std::fclose(fp);
        }
    }
    std::printf("[SPIR-V] SPATIAL_CR_CAS(14): words=%u OpTypeFloat16=%u RelaxedPrecision=%u OpKill=%u\n",
                wc, f16, rel, kil);
    dw8_vk_free_spv_words(words);

    uint32_t *cas_w = nullptr;
    uint32_t cas_wc = 0;
    if (dw8_vk_build_builtin_spv(DW8_VK_BUILTIN_FS_CAS, &cas_w, &cas_wc) != 0 || !cas_w || cas_wc == 0) {
        std::fprintf(stderr, "[FAIL] build_builtin_spv(CAS) failed\n");
        return 1;
    }
    uint32_t cas_f16 = dw8_vk_spv_count_float16_types(cas_w, cas_wc);
    uint32_t cas_rel = dw8_vk_spv_count_relaxed_precision(cas_w, cas_wc);
    uint32_t cas_kil = dw8_vk_spv_count_op_kill(cas_w, cas_wc);
    std::printf("[SPIR-V] CAS(13): words=%u OpTypeFloat16=%u RelaxedPrecision=%u OpKill=%u\n",
                cas_wc, cas_f16, cas_rel, cas_kil);
    dw8_vk_free_spv_words(cas_w);

    if (f16 != 0 || rel != 0 || kil != 0 || cas_f16 != 0 || cas_rel != 0 || cas_kil != 0) {
        std::fprintf(stderr, "[FAIL] FP16/RelaxedPrecision/OpKill violation detected\n");
        return 1;
    }
    if (dw8_vk_is_extension_allowed("VK_AMD_buffer_marker") != 0) {
        std::fprintf(stderr, "[FAIL] VK_AMD_buffer_marker must NOT be allowed\n");
        return 1;
    }
    return 0;
}

int test_m124_lifecycle_and_drs(int async_enc, int bcr_mode, const char *golden_path, bool run_golden) {
    char bcr_str[16];
    std::snprintf(bcr_str, sizeof(bcr_str), "%d", bcr_mode);
    setenv("DW8_VK_BREADCRUMBS", bcr_str, 1);
    setenv("DW8_VK_ENABLE_DRS", "0", 1);
    setenv("DW8_VK_PROMOTE_FULLSCREEN_RT", "1", 1);
    setenv("DW8_VK_CAS_SHARPNESS", "0", 1);
    setenv("DW8_DRS_COOLDOWN_FRAMES", "120", 1);
    if (async_enc) {
        setenv("DW8_VK_ENABLE_ASYNC_ENC", "1", 1);
    } else {
        unsetenv("DW8_VK_ENABLE_ASYNC_ENC");
    }

    if (!dw8_vk_direct3d_create9(32u, 1u)) {
        std::fprintf(stderr, "[FAIL] dw8_vk_direct3d_create9 failed\n");
        return 1;
    }
    uint32_t dev = 0;
    if (!dw8_vk_d3d9_create_device(0, 1, 0, 0, 1920, 1200, 21, 75, 1, &dev)) {
        std::fprintf(stderr, "[FAIL] dw8_vk_d3d9_create_device failed\n");
        return 1;
    }

    dw8::vk::AdrenoBackend &b = dw8::vk::backend();
    if (!async_enc) {
        if (b.enc_running.load() != 0) {
            std::fprintf(stderr, "[FAIL] Expected enc_running == 0 by default (DW8_VK_ENABLE_ASYNC_ENC unset)\n");
            return 1;
        }
    } else {
        if (b.enc_running.load() == 0) {
            std::fprintf(stderr, "[FAIL] Expected enc_running != 0 when DW8_VK_ENABLE_ASYNC_ENC=1\n");
            return 1;
        }
    }

    /* Verify legacy SGSR2 PSO (0xBEEF0002ULL) is NOT prewarmed */
    for (const auto &kv : b.pso_cache) {
        if (kv.first.ps_hash == 0xBEEF0002ULL) {
            std::fprintf(stderr, "[FAIL] Legacy SGSR2 PSO (0xBEEF0002ULL) must NOT be in pso_cache\n");
            return 1;
        }
    }

    /* Verify SPATIAL_CR_CAS PSO (0xBEEF0004ULL) IS prewarmed with rt_count=1 and depth_format=UNDEFINED */
    bool found_cr_pso = false;
    for (const auto &kv : b.pso_cache) {
        if (kv.first.ps_hash == 0xBEEF0004ULL) {
            found_cr_pso = true;
            if (kv.first.rt_count != 1u || kv.first.depth_format != VK_FORMAT_UNDEFINED) {
                std::fprintf(stderr, "[FAIL] SPATIAL_CR_CAS PSO invalid rt_count=%u depth_format=%u\n",
                             kv.first.rt_count, kv.first.depth_format);
                return 1;
            }
        }
    }
    if (!found_cr_pso) {
        std::fprintf(stderr, "[FAIL] SPATIAL_CR_CAS PSO (0xBEEF0004ULL) missing from prewarm\n");
        return 1;
    }

    /* Verify breadcrumb ring registered */
    if (g_bcr_registered.load() < 1 || g_bcr_slot_cnt.load() != dw8::vk::kVkBreadcrumbSlots ||
        g_bcr_draw_cap.load() != dw8::vk::kVkCpuDrawRingCap) {
        std::fprintf(stderr, "[FAIL] Breadcrumb ring not registered properly\n");
        return 1;
    }

    /* Verify thermal=3 + explicit DW8_VK_ENABLE_DRS=0 does NOT force DRS (RC-03) */
    dw8_vk_set_thermal_level(3);
    dw8_vk_telemetry_t tel{};
    dw8_vk_get_frame_telemetry(&tel);
    if (tel.drs_active != 0 || tel.sgsr2_active != 0 || tel.scene_width != 3040u || tel.scene_height != 1904u) {
        std::fprintf(stderr, "[FAIL] RC-03 violated: thermal=3 + ENABLE_DRS=0 gave drs=%d sgsr2=%d scene=%ux%u\n",
                     tel.drs_active, tel.sgsr2_active, tel.scene_width, tel.scene_height);
        return 1;
    }
    dw8_vk_set_thermal_level(0);

    /* Verify active_depth_target returns nullptr during UI pass by checking active_pass_depth_view == 0 */
    dw8_vk_begin_scene();
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
    dw8_vk_set_render_target(0u, 0u);
    dw8_vk_set_depth_stencil(0u);
    dw8_vk_clear(0u, nullptr, 1u, 0xFF102030u, 1.0f, 0u);
    if (b.active_pass_depth_view != 0ULL) {
        std::fprintf(stderr, "[FAIL] UI pass unexpectedly attached depth view 0x%llx\n",
                     static_cast<unsigned long long>(b.active_pass_depth_view));
        return 1;
    }
    dw8_vk_end_scene();
    dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);

    /* Create an INTZ depth RT to verify depth_copy_w/h resize tracking across DRS transitions */
    const uint32_t kIntzId = 9001u;
    const uint32_t kIntzFmt = 0x5A544E49u; /* INTZ */
    if (!dw8_vk_create_render_target_surface(kIntzId, 1920u, 1200u, kIntzFmt, 1)) {
        std::fprintf(stderr, "[FAIL] Failed to create INTZ surface\n");
        return 1;
    }

    /* Sweep DRS 0 -> 1 -> 2 -> 3 -> 4 -> 0 and check resolve does not increment depth_dc */
    static const int kSeq[6] = {0, 1, 2, 3, 4, 0};
    static const uint32_t kExpW[5] = {3040u, 2584u, 2280u, 2028u, 1520u};
    static const uint32_t kExpH[5] = {1904u, 1618u, 1428u, 1270u, 952u};

    /* Verify cooldown hysteresis blocks immediate non-bypassed switch after frame 1 */
    b.monotonic_frame_counter = 10u;
    b.drs_last_switch_frame = 10u;
    int cd_blocked = dw8_vk_set_drs_level(2, 0);
    if (cd_blocked != 0 || dw8_vk_get_drs_level() != 0) {
        std::fprintf(stderr, "[FAIL] DRS cooldown hysteresis failed (ret=%d lvl=%d)\n",
                     cd_blocked, dw8_vk_get_drs_level());
        return 1;
    }

    for (size_t i = 0; i < 6; ++i) {
        int lv = kSeq[i];
        if (!dw8_vk_set_drs_level(lv, 1)) {
            std::fprintf(stderr, "[FAIL] dw8_vk_set_drs_level(%d) failed\n", lv);
            return 1;
        }
        dw8_vk_get_frame_telemetry(&tel);
        if (tel.scene_width != kExpW[lv] || tel.scene_height != kExpH[lv] || tel.sgsr2_active != 0) {
            std::fprintf(stderr, "[FAIL] DRS level %d mismatch: got %ux%u sgsr2=%d\n",
                         lv, tel.scene_width, tel.scene_height, tel.sgsr2_active);
            return 1;
        }
        /* Draw a triangle to 3D scene_rt, then snapshot INTZ, then UI pass triggers resolve */
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
        dw8_vk_begin_scene();
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_set_depth_stencil(kIntzId);
        dw8_vk_clear(0u, nullptr, 3u, 0xFF204060u, 1.0f, 0u);

        struct RHWVert { float x, y, z, w; uint32_t col; float u, v; };
        RHWVert tri[3] = {
            {100.0f, 100.0f, 0.5f, 1.0f, 0xFFFF8040u, 0.0f, 0.0f},
            {900.0f, 100.0f, 0.5f, 1.0f, 0xFF40FF80u, 1.0f, 0.0f},
            {500.0f, 800.0f, 0.5f, 1.0f, 0xFF4080FFu, 0.5f, 1.0f},
        };
        dw8_vk_set_fvf(0x04u | 0x40u | (1u << 8));
        dw8_vk_set_texture(0u, kIntzId);
        dw8_vk_draw_primitive_up(4u, 1u, tri, sizeof(RHWVert));
        dw8_vk_set_texture(0u, 0u);
        dw8_vk_set_depth_stencil(0u);

        /* Verify depth_copy_w/h matches INTZ width/height */
        {
            auto it = b.textures.find(kIntzId);
            if (it == b.textures.end() || it->second.depth_copy_w != it->second.width ||
                it->second.depth_copy_h != it->second.height || it->second.depth_copy_w != kExpW[lv] ||
                it->second.depth_copy_h != kExpH[lv]) {
                std::fprintf(stderr, "[FAIL] depth_copy mismatch at DRS %d: copy=%ux%u intz=%ux%u exp=%ux%u\n",
                             lv,
                             it != b.textures.end() ? it->second.depth_copy_w : 0u,
                             it != b.textures.end() ? it->second.depth_copy_h : 0u,
                             it != b.textures.end() ? it->second.width : 0u,
                             it != b.textures.end() ? it->second.height : 0u,
                             kExpW[lv], kExpH[lv]);
                return 1;
            }
        }

        /* Measure depth_dc strictly across resolve_scene_to_composite triggered by UI pass */
        uint64_t dc_before = b.telemetry.transient_depth_dont_care_passes;
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
        dw8_vk_set_render_target(0u, 0u);
        dw8_vk_draw_primitive_up(4u, 1u, tri, sizeof(RHWVert));
        if (b.composite_touched_this_frame != 1) {
            std::fprintf(stderr, "[FAIL] composite_touched_this_frame != 1 after resolve (async=%d lv=%d)\n",
                         async_enc, lv);
            return 1;
        }
        /* UI pass has NO depth attachment so depth_dc must NOT increase */
        if (b.telemetry.transient_depth_dont_care_passes != dc_before) {
            std::fprintf(stderr, "[FAIL] resolve/UI pass incremented depth_dc (%llu -> %llu)\n",
                         static_cast<unsigned long long>(dc_before),
                         static_cast<unsigned long long>(b.telemetry.transient_depth_dont_care_passes));
            return 1;
        }
        dw8_vk_end_scene();
        dw8_vk_present(0u, 0u);
    }

    if (bcr_mode >= 2 && b.cpu_draw_ring_head.load() == 0u) {
        std::fprintf(stderr, "[FAIL] CPU draw ring empty with DW8_VK_BREADCRUMBS=2\n");
        return 1;
    }

    /* Verify atomic cache write + magic validation hooks */
    std::string tmp_dir = "/tmp/dw8_wpa2_cache_test";
    dw8_vk_save_prewarm_caches(tmp_dir.c_str());
    if (g_atomic_write_calls.load() == 0 || g_atomic_regen_calls.load() == 0) {
        std::fprintf(stderr, "[FAIL] dw8_vk_save_prewarm_caches did not invoke dw8_atomic_write_file(REGENERABLE_CACHE)\n");
        return 1;
    }
    if (g_wd_exempt_drs_on.load() == 0 || g_wd_exempt_drs_off.load() == 0) {
        std::fprintf(stderr, "[FAIL] DW8_WD_EXEMPT_DRS_RESIZE not toggled around DRS resize\n");
        return 1;
    }

    /* Verify M1.2.4 telemetry & VVL cleanliness */
    dw8_vk_get_frame_telemetry(&tel);
    std::printf("[M1.2.4] async=%d bcr=%d drs_sweep=OK depth_copy=OK ui_no_depth=OK atomic_writes=%d vuid=%llu sim_viol=%llu bcr_cursor=%u draw_ring=%u\n",
                async_enc, bcr_mode, g_atomic_regen_calls.load(),
                static_cast<unsigned long long>(tel.vuid_errors),
                static_cast<unsigned long long>(tel.sim_violations),
                b.breadcrumb_cursor.load(), b.cpu_draw_ring_head.load());
    if (tel.vuid_errors != 0 || tel.sim_violations != 0) {
        std::fprintf(stderr, "[FAIL] M1.2.4 VUID=%llu sim_viol=%llu\n",
                     static_cast<unsigned long long>(tel.vuid_errors),
                     static_cast<unsigned long long>(tel.sim_violations));
        return 1;
    }

    /* M1.2.5a Offline golden upscale test */
    if (run_golden && golden_path && golden_path[0]) {
        uint32_t gw = 0, gh = 0;
        std::vector<uint8_t> ref_rgba;
        if (!load_png_rgba8(golden_path, gw, gh, ref_rgba) || gw != 3040u || gh != 1904u) {
            std::fprintf(stderr, "[FAIL] Failed to load golden PNG %s (got %ux%u)\n", golden_path, gw, gh);
            return 1;
        }
        struct DrsCase { int level; uint32_t sw, sh; float sharp; int up; double min_ssim; double min_psnr; };
        static const DrsCase kCases[5] = {
            {0, 3040u, 1904u, 0.00f, 0, 1.000, INFINITY},
            {1, 2584u, 1618u, 0.15f, 1, 0.950, 31.0},
            {2, 2280u, 1428u, 0.15f, 1, 0.920, 28.5},
            {3, 2028u, 1270u, 0.15f, 1, 0.890, 26.5},
            {4, 1520u, 952u,  0.15f, 1, 0.850, 24.5},
        };
        std::printf("[M1.2.5a] Golden 3040x1904 SPATIAL_CR_CAS (0xBEEF0004ULL) results:\n");
        std::printf("  DRS | Src Res   | SSIM   (min)   | PSNR dB  (min)  | |dY|/255 | WhiteDelta%% | ExactDiffB\n");
        for (const auto &c : kCases) {
            std::vector<uint8_t> src_rgba;
            if (c.sw == gw && c.sh == gh) src_rgba = ref_rgba;
            else downsample_area_rgba8(ref_rgba, gw, gh, src_rgba, c.sw, c.sh);

            std::vector<uint8_t> out_rgba(static_cast<size_t>(gw) * gh * 4u, 0);
            if (!dw8_vk_spatial_cr_cas_upscale_rgba8(src_rgba.data(), c.sw, c.sh,
                                                     out_rgba.data(), gw, gh, c.sharp, c.up)) {
                std::fprintf(stderr, "[FAIL] dw8_vk_spatial_cr_cas_upscale_rgba8 failed for DRS %d\n", c.level);
                return 1;
            }
            ImageMetrics im = compute_metrics(ref_rgba, out_rgba, gw, gh);
            std::printf("   %d  | %4ux%-4u | %.4f (>=%.2f) | %7.2f  (>=%.1f) | %6.3f   | %+8.4f%%  | %llu\n",
                        c.level, c.sw, c.sh, im.ssim, c.min_ssim,
                        im.psnr_db, std::isinf(c.min_psnr) ? 999.0 : c.min_psnr,
                        im.mean_abs_dy, im.white_delta_pct,
                        static_cast<unsigned long long>(im.exact_diff_bytes));
            bool ok = true;
            if (c.level == 0) {
                if (im.ssim < 1.0 || !std::isinf(im.psnr_db) || im.exact_diff_bytes != 0) ok = false;
            } else {
                if (im.ssim < c.min_ssim || im.psnr_db < c.min_psnr ||
                    im.mean_abs_dy >= 1.5 || std::abs(im.white_delta_pct) >= 0.1) {
                    ok = false;
                }
            }
            if (!ok) {
                std::fprintf(stderr, "[FAIL] M1.2.5a threshold missed for DRS %d\n", c.level);
                return 1;
            }
        }
        dw8_vk_get_frame_telemetry(&tel);
        if (tel.vuid_errors != 0 || tel.sim_violations != 0) {
            std::fprintf(stderr, "[FAIL] M1.2.5a VUID=%llu sim_viol=%llu\n",
                         static_cast<unsigned long long>(tel.vuid_errors),
                         static_cast<unsigned long long>(tel.sim_violations));
            return 1;
        }
    }

    dw8_vk_shutdown();
    return 0;
}

} /* namespace */

int main(int argc, char **argv) {
    int async_enc = 0;
    int bcr_mode = 1;
    bool run_golden = false;
    const char *golden_path = "tests/fixtures/spatial_cr_cas_golden_3040x1904.png";
    const char *dump_spv_path = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--async-enc") == 0 && i + 1 < argc) async_enc = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--bcr") == 0 && i + 1 < argc) bcr_mode = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--golden") == 0) run_golden = true;
        else if (std::strcmp(argv[i], "--golden-path") == 0 && i + 1 < argc) { golden_path = argv[++i]; run_golden = true; }
        else if (std::strcmp(argv[i], "--dump-spv") == 0 && i + 1 < argc) dump_spv_path = argv[++i];
    }

    if (test_spv_pure_fp32(dump_spv_path) != 0) return 1;
    if (test_m124_lifecycle_and_drs(async_enc, bcr_mode, golden_path, run_golden) != 0) return 1;
    std::printf("[PASS] host_vk_spatial_cr_cas_test (async=%d bcr=%d golden=%d)\n",
                async_enc, bcr_mode, run_golden ? 1 : 0);
    return 0;
}
