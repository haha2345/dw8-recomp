/*
 * runtime/vk_adreno/vk_pso_prewarm.cpp
 *
 * Phase B Milestone M2.4 (WP-B3 | P1-07, RT-02, RT-03, RT-06, RT-12):
 *   1. 6D driver .cache / .cache.meta fingerprint & OTA UUID-flip atomic self-heal
 *      (DW8_PSO_UUID_CHECK=1; strictly for driver binary .cache/.cache.meta).
 *   2. Out-of-lock multi-threaded PSO precompilation (DW8_PSO_PARALLEL_THREADS,
 *      default min(8, online_cores)) using read-only VkShaderModule maps,
 *      per-worker private VkPipelineCache, vkMergePipelineCaches, and
 *      DW8_WD_EXEMPT_PSO_PREWARM watchdog exemption.
 *   3. Incremental runtime-learned recipe log user_learned.dw8vk
 *      (DW8_PSO_USER_LEARNED=1, frozen 64B "D8V2" PsoKey + Castagnoli CRC32C,
 *      corrupted/truncated tail recovery, and >8 MiB atomic deduplicating compaction).
 */
#include "vk_pso_prewarm.h"
#include "../core/dw8_abi.h"
#include "../win32/atomic_file.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#endif

extern "C" {
__attribute__((weak)) void     dw8_watchdog_heartbeat(int thread_slot);
__attribute__((weak)) void     dw8_watchdog_set_exempt(uint32_t mask, int enable);
__attribute__((weak)) uint32_t dw8_watchdog_get_effective_exempt(void);
}

namespace fs = std::filesystem;

namespace dw8::vk {

namespace {

uint32_t g_pso_crc32c_tab[256];
std::once_flag g_pso_crc32c_once;

void init_pso_crc32c_tab() {
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t crc = i;
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0x82F63B78u;
            } else {
                crc >>= 1;
            }
        }
        g_pso_crc32c_tab[i] = crc;
    }
}

bool env_default_on(const char *name) {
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

bool env_is_truthy(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0] || std::strcmp(v, "0") == 0) return false;
    return true;
}

bool same_directory_path(const fs::path &a, const fs::path &b) {
    if (a.empty() || b.empty()) return false;
    std::error_code ec;
    if (fs::exists(a, ec) && fs::exists(b, ec)) {
        std::error_code ec_eq;
        bool eq = fs::equivalent(a, b, ec_eq);
        if (!ec_eq) return eq;
    }
    std::error_code ec1, ec2;
    fs::path ca = fs::weakly_canonical(a, ec1);
    fs::path cb = fs::weakly_canonical(b, ec2);
    if (!ec1 && !ec2) return ca == cb;
    return a.lexically_normal() == b.lexically_normal();
}

bool read_file_bytes(const fs::path &p, std::vector<uint8_t> &out) {
    out.clear();
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return false;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    auto pos = ifs.tellg();
    if (pos < 0) return false;
    const size_t sz = static_cast<size_t>(pos);
    out.resize(sz);
    if (sz > 0) {
        ifs.seekg(0);
        ifs.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(sz));
        if (!ifs) return false;
    }
    return true;
}

bool write_all_raw_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t w = ::write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += static_cast<size_t>(w);
    }
    return true;
}

#if defined(__linux__) || defined(__ANDROID__)
void widen_worker_cpu_affinity_for_prewarm() {
    long ncpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus <= 1) return;
    cpu_set_t cur_set;
    CPU_ZERO(&cur_set);
    if (::sched_getaffinity(0, sizeof(cur_set), &cur_set) == 0 &&
        CPU_COUNT(&cur_set) >= ncpus) {
        return;
    }
    cpu_set_t full_set;
    CPU_ZERO(&full_set);
    const int lim = static_cast<int>(std::min<long>(ncpus, CPU_SETSIZE));
    for (int c = 0; c < lim; ++c) {
        CPU_SET(c, &full_set);
    }
    (void)::sched_setaffinity(0, sizeof(full_set), &full_set);
}
#else
void widen_worker_cpu_affinity_for_prewarm() {}
#endif

struct WatchdogPrewarmExemptGuard {
    WatchdogPrewarmExemptGuard() {
        if (dw8_watchdog_set_exempt) {
            dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 1);
        }
    }
    ~WatchdogPrewarmExemptGuard() {
        if (dw8_watchdog_set_exempt) {
            dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 0);
        }
    }
    WatchdogPrewarmExemptGuard(const WatchdogPrewarmExemptGuard &) = delete;
    WatchdogPrewarmExemptGuard &operator=(const WatchdogPrewarmExemptGuard &) = delete;
};

struct LearnedEntry {
    PsoKey key{};
    uint32_t options_hash32 = 0u;
    std::vector<VertexAttrDesc> attrs;
};

/* Parse valid prefix of user_learned.dw8vk; stops at first bad/truncated record and sets out_valid_bytes. */
void parse_user_learned_buffer(const uint8_t *raw, size_t len,
                               std::vector<LearnedEntry> &out_entries,
                               size_t &out_valid_bytes) {
    out_entries.clear();
    size_t pos = 0u;
    while (pos < len) {
        if (pos + sizeof(Dw8UserLearnedRecPrefix) + sizeof(uint32_t) > len) {
            break;
        }
        Dw8UserLearnedRecPrefix pfx{};
        std::memcpy(&pfx, raw + pos, sizeof(pfx));
        if (pfx.magic_rec != kUserLearnedRecordMagic) {
            break;
        }
        if (pfx.attr_count > kUserLearnedMaxAttrs) {
            break;
        }
        const uint32_t expected_total =
            static_cast<uint32_t>(sizeof(Dw8UserLearnedRecPrefix)) +
            pfx.attr_count * static_cast<uint32_t>(sizeof(VertexAttrDesc)) +
            static_cast<uint32_t>(sizeof(uint32_t));
        if (pfx.total_bytes != expected_total || pos + pfx.total_bytes > len) {
            break;
        }
        uint32_t stored_crc = 0u;
        std::memcpy(&stored_crc, raw + pos + pfx.total_bytes - sizeof(uint32_t), sizeof(uint32_t));
        const uint32_t calc_crc = pso_crc32c(raw + pos, pfx.total_bytes - sizeof(uint32_t));
        if (calc_crc != stored_crc) {
            break;
        }

        LearnedEntry ent{};
        ent.key = pfx.key;
        ent.options_hash32 = pfx.options_hash32;
        if (pfx.attr_count > 0u) {
            ent.attrs.resize(pfx.attr_count);
            std::memcpy(ent.attrs.data(),
                        raw + pos + sizeof(Dw8UserLearnedRecPrefix),
                        static_cast<size_t>(pfx.attr_count) * sizeof(VertexAttrDesc));
        }
        out_entries.push_back(std::move(ent));
        pos += pfx.total_bytes;
    }
    out_valid_bytes = pos;
}

} /* namespace */

uint32_t pso_crc32c(const void *data, size_t len) {
    std::call_once(g_pso_crc32c_once, init_pso_crc32c_tab);
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc = g_pso_crc32c_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

bool pso_uuid_check_enabled() {
    return env_default_on("DW8_PSO_UUID_CHECK");
}

bool pso_user_learned_enabled() {
    return env_is_truthy("DW8_PSO_USER_LEARNED") || env_is_truthy("DW8_VK_ENABLE_PREWARM");
}

uint32_t resolve_pso_parallel_threads() {
    if (const char *v = std::getenv("DW8_PSO_PARALLEL_THREADS"); v && v[0]) {
        char *endp = nullptr;
        long parsed = std::strtol(v, &endp, 0);
        if (endp != v && parsed > 0) {
            return static_cast<uint32_t>(std::min<long>(32, std::max<long>(1, parsed)));
        }
    }
    uint32_t cores = 0u;
#if defined(__linux__) || defined(__ANDROID__)
    long sc = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (sc > 0) cores = static_cast<uint32_t>(sc);
#endif
    if (cores == 0u) {
        cores = std::thread::hardware_concurrency();
    }
    if (cores == 0u) {
        cores = 4u;
    }
    return std::min<uint32_t>(8u, std::max<uint32_t>(1u, cores));
}

std::string effective_prewarm_write_dir(const AdrenoBackend &b) {
    if (const char *sd = std::getenv("DW8_VK_SAVE_PREWARM_DIR"); sd && sd[0]) {
        return std::string(sd);
    }
    return b.prewarm_dir;
}

Dw8PipelineCacheMeta build_expected_pipeline_cache_meta(const AdrenoBackend &b,
                                                        uint32_t expected_opt_hash32) {
    Dw8PipelineCacheMeta meta{};
    meta.magic = kPsoCacheMetaMagic;
    meta.schema_ver = kPsoCacheSixDimSchema;
    meta.vendorID = b.phys_props.vendorID;
    meta.deviceID = b.phys_props.deviceID;
    meta.driverVersion = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;
    std::memcpy(meta.pipelineCacheUUID, b.phys_props.pipelineCacheUUID, sizeof(meta.pipelineCacheUUID));
    meta.options_hash32 = expected_opt_hash32;
    meta.crc32c = pso_crc32c(&meta, offsetof(Dw8PipelineCacheMeta, crc32c));
    return meta;
}

bool verify_pipeline_cache_6d(const Dw8PipelineCacheMeta &expected,
                              const void *cache_bytes, size_t cache_len,
                              const void *meta_bytes, size_t meta_len) {
    if (!cache_bytes || cache_len < 32u) return false;
    if (!meta_bytes || meta_len != sizeof(Dw8PipelineCacheMeta)) return false;

    uint32_t exp_magic = kPsoCacheMetaMagic;
    if (!dw8_validate_magic_u32(meta_bytes, meta_len, &exp_magic)) {
        return false;
    }

    Dw8PipelineCacheMeta got{};
    std::memcpy(&got, meta_bytes, sizeof(got));
    const uint32_t calc_crc = pso_crc32c(&got, offsetof(Dw8PipelineCacheMeta, crc32c));
    if (got.crc32c != calc_crc) return false;

    /* 1. Verify all 6 dimensions in .cache.meta */
    if (got.schema_ver != expected.schema_ver ||
        got.vendorID != expected.vendorID ||
        got.deviceID != expected.deviceID ||
        got.driverVersion != expected.driverVersion ||
        std::memcmp(got.pipelineCacheUUID, expected.pipelineCacheUUID, 16) != 0 ||
        got.options_hash32 != expected.options_hash32) {
        return false;
    }

    /* 2. Cross-check standard Vulkan 1.0 VkPipelineCacheHeaderVersionOne inside .cache binary */
    const uint8_t *cb = static_cast<const uint8_t *>(cache_bytes);
    uint32_t hdr_len = 0u, hdr_ver = 0u, c_vendor = 0u, c_device = 0u;
    std::memcpy(&hdr_len,  cb + 0,  4);
    std::memcpy(&hdr_ver,  cb + 4,  4);
    std::memcpy(&c_vendor, cb + 8,  4);
    std::memcpy(&c_device, cb + 12, 4);
    if (hdr_len < 32u || hdr_len > cache_len || hdr_ver != VK_PIPELINE_CACHE_HEADER_VERSION_ONE) {
        return false;
    }
    if (c_vendor != expected.vendorID ||
        c_device != expected.deviceID ||
        std::memcmp(cb + 16, expected.pipelineCacheUUID, 16) != 0) {
        return false;
    }
    return true;
}

bool ensure_main_pipeline_cache_created(AdrenoBackend &b) {
    if (b.device == VK_NULL_HANDLE || !b.vk.pfn_vkCreatePipelineCache) return false;
    if (b.pipeline_cache != VK_NULL_HANDLE) return true;
    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (b.pso_cache_loaded_valid && !b.loaded_pipeline_cache_blob.empty()) {
        pcci.initialDataSize = b.loaded_pipeline_cache_blob.size();
        pcci.pInitialData = b.loaded_pipeline_cache_blob.data();
    }
    return b.vk.pfn_vkCreatePipelineCache(b.device, &pcci, nullptr, &b.pipeline_cache) == VK_SUCCESS;
}

bool load_driver_pipeline_cache_6d(AdrenoBackend &b, const char *prewarm_dir,
                                   uint32_t expected_opt_hash32) {
    if (!prewarm_dir || !prewarm_dir[0]) return false;
    if (b.phys == VK_NULL_HANDLE) return false;

    const fs::path dir(prewarm_dir);
    const uint32_t drv_ver = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;
    char cache_name[64];
    std::snprintf(cache_name, sizeof(cache_name), "pipeline_cache_0x%08X.cache", drv_ver);
    const fs::path pcache_path = dir / cache_name;
    const fs::path pmeta_path  = dir / (std::string(cache_name) + ".meta");

    const std::string write_dir = effective_prewarm_write_dir(b);
    const bool can_mutate_dir = !write_dir.empty() && same_directory_path(dir, fs::path(write_dir));

    std::error_code ec;
    if (!fs::is_regular_file(pcache_path, ec)) {
        if (can_mutate_dir && fs::is_regular_file(pmeta_path, ec)) {
            fs::remove(pmeta_path, ec);
        }
        if (!b.pso_cache_loaded_valid) {
            b.pso_cache_self_heal_pending = true;
        }
        return false;
    }

    std::vector<uint8_t> cache_bytes;
    if (!read_file_bytes(pcache_path, cache_bytes)) {
        b.pso_cache_self_heal_pending = true;
        return false;
    }

    if (pso_uuid_check_enabled()) {
        std::vector<uint8_t> meta_bytes;
        (void)read_file_bytes(pmeta_path, meta_bytes);
        const Dw8PipelineCacheMeta expected = build_expected_pipeline_cache_meta(b, expected_opt_hash32);
        if (!verify_pipeline_cache_6d(expected,
                                      cache_bytes.data(), cache_bytes.size(),
                                      meta_bytes.empty() ? nullptr : meta_bytes.data(), meta_bytes.size())) {
            b.pso_cache_uuid_mismatches++;
            b.pso_cache_loaded_valid = false;
            b.loaded_pipeline_cache_blob.clear();
            b.pso_cache_self_heal_pending = true;
            std::fprintf(stderr,
                         "[vk_adreno] DW8_PSO_UUID_CHECK=1: 6D .cache/.cache.meta fingerprint mismatch for %s "
                         "(drv=0x%08X vendor=0x%04X dev=0x%04X uuid0=0x%02X); deleting stale .cache and rebuilding\n",
                         pcache_path.c_str(), expected.driverVersion, expected.vendorID,
                         expected.deviceID, expected.pipelineCacheUUID[0]);
            if (can_mutate_dir) {
                fs::remove(pcache_path, ec);
                fs::remove(pmeta_path, ec);
            }
            if (b.device != VK_NULL_HANDLE && b.vk.pfn_vkCreatePipelineCache) {
                if (b.pipeline_cache != VK_NULL_HANDLE && b.vk.pfn_vkDestroyPipelineCache) {
                    b.vk.pfn_vkDestroyPipelineCache(b.device, b.pipeline_cache, nullptr);
                    b.pipeline_cache = VK_NULL_HANDLE;
                }
                VkPipelineCacheCreateInfo empty_ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
                b.vk.pfn_vkCreatePipelineCache(b.device, &empty_ci, nullptr, &b.pipeline_cache);
            }
            return false;
        }
    }

    b.loaded_pipeline_cache_blob = std::move(cache_bytes);
    b.pso_cache_loaded_valid = true;
    b.pso_cache_self_heal_pending = false;

    if (b.device != VK_NULL_HANDLE && b.vk.pfn_vkCreatePipelineCache) {
        if (b.pipeline_cache != VK_NULL_HANDLE && b.vk.pfn_vkDestroyPipelineCache) {
            b.vk.pfn_vkDestroyPipelineCache(b.device, b.pipeline_cache, nullptr);
            b.pipeline_cache = VK_NULL_HANDLE;
        }
        VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        pcci.initialDataSize = b.loaded_pipeline_cache_blob.size();
        pcci.pInitialData = b.loaded_pipeline_cache_blob.data();
        b.vk.pfn_vkCreatePipelineCache(b.device, &pcci, nullptr, &b.pipeline_cache);
    }
    return true;
}

bool save_driver_pipeline_cache_6d_atomic(AdrenoBackend &b, const char *prewarm_dir,
                                          uint32_t expected_opt_hash32) {
    if (!prewarm_dir || !prewarm_dir[0]) return false;
    if (b.device == VK_NULL_HANDLE || b.pipeline_cache == VK_NULL_HANDLE || !b.vk.pfn_vkGetPipelineCacheData) {
        return false;
    }

    size_t sz = 0u;
    if (b.vk.pfn_vkGetPipelineCacheData(b.device, b.pipeline_cache, &sz, nullptr) != VK_SUCCESS || sz < 32u) {
        return false;
    }
    std::vector<uint8_t> data(sz);
    if (b.vk.pfn_vkGetPipelineCacheData(b.device, b.pipeline_cache, &sz, data.data()) != VK_SUCCESS || sz < 32u) {
        return false;
    }
    data.resize(sz);

    std::error_code ec;
    const fs::path dir(prewarm_dir);
    fs::create_directories(dir, ec);

    const uint32_t drv_ver = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;
    char cache_name[64];
    std::snprintf(cache_name, sizeof(cache_name), "pipeline_cache_0x%08X.cache", drv_ver);
    const fs::path pcache_path = dir / cache_name;
    const fs::path pmeta_path  = dir / (std::string(cache_name) + ".meta");

    const Dw8PipelineCacheMeta meta = build_expected_pipeline_cache_meta(b, expected_opt_hash32);
    uint32_t exp_magic = kPsoCacheMetaMagic;
    if (!dw8_validate_magic_u32(&meta, sizeof(meta), &exp_magic)) {
        return false;
    }

    const int rc_cache = dw8_atomic_write_file(pcache_path.c_str(), data.data(), data.size(),
                                               DW8_ATOMIC_REGENERABLE_CACHE);
    if (rc_cache != 0) {
        std::fprintf(stderr, "[vk_adreno] WARN: atomic .cache write rc=%d for %s\n",
                     rc_cache, pcache_path.c_str());
        return false;
    }
    const int rc_meta = dw8_atomic_write_file(pmeta_path.c_str(), &meta, sizeof(meta),
                                              DW8_ATOMIC_REGENERABLE_CACHE);
    if (rc_meta != 0) {
        std::fprintf(stderr, "[vk_adreno] WARN: atomic .cache.meta write rc=%d for %s\n",
                     rc_meta, pmeta_path.c_str());
        return false;
    }

    if (b.pso_cache_self_heal_pending) {
        b.pso_cache_self_heals++;
        b.pso_cache_self_heal_pending = false;
    }
    return true;
}

std::vector<uint8_t> serialize_user_learned_record(const PsoKey &key,
                                                   uint32_t options_hash32,
                                                   const std::vector<VertexAttrDesc> &attrs) {
    const uint32_t acnt = static_cast<uint32_t>(
        std::min<size_t>(attrs.size(), static_cast<size_t>(kUserLearnedMaxAttrs)));
    const uint32_t abytes = acnt * static_cast<uint32_t>(sizeof(VertexAttrDesc));
    const uint32_t total_bytes =
        static_cast<uint32_t>(sizeof(Dw8UserLearnedRecPrefix)) + abytes +
        static_cast<uint32_t>(sizeof(uint32_t));

    Dw8UserLearnedRecPrefix pfx{};
    pfx.magic_rec = kUserLearnedRecordMagic;
    pfx.total_bytes = total_bytes;
    pfx.key = key;
    pfx.options_hash32 = options_hash32;
    pfx.attr_count = acnt;

    std::vector<uint8_t> rec(total_bytes);
    std::memcpy(rec.data(), &pfx, sizeof(pfx));
    if (abytes > 0u) {
        std::memcpy(rec.data() + sizeof(pfx), attrs.data(), abytes);
    }
    const uint32_t crc = pso_crc32c(rec.data(), total_bytes - sizeof(uint32_t));
    std::memcpy(rec.data() + total_bytes - sizeof(uint32_t), &crc, sizeof(uint32_t));
    return rec;
}

bool compact_user_learned_file_atomic(const char *file_path, uint32_t fallback_opt_hash32) {
    if (!file_path || !file_path[0]) return false;
    std::vector<uint8_t> raw;
    if (!read_file_bytes(fs::path(file_path), raw)) return false;

    std::vector<LearnedEntry> entries;
    size_t valid_bytes = 0u;
    parse_user_learned_buffer(raw.data(), raw.size(), entries, valid_bytes);

    struct DedupVal {
        uint32_t options_hash32 = 0u;
        std::vector<VertexAttrDesc> attrs;
    };
    std::unordered_map<PsoKey, DedupVal, PsoKeyHash> dedup;
    dedup.reserve(entries.size());
    for (auto &e : entries) {
        const uint32_t oh = e.options_hash32 ? e.options_hash32 : fallback_opt_hash32;
        auto it = dedup.find(e.key);
        if (it == dedup.end()) {
            dedup[e.key] = DedupVal{oh, std::move(e.attrs)};
        } else {
            if (!e.attrs.empty()) it->second.attrs = std::move(e.attrs);
            if (oh != 0u) it->second.options_hash32 = oh;
        }
    }

    std::vector<PsoKey> sorted_keys;
    sorted_keys.reserve(dedup.size());
    for (const auto &kv : dedup) {
        sorted_keys.push_back(kv.first);
    }
    std::sort(sorted_keys.begin(), sorted_keys.end(), [](const PsoKey &a, const PsoKey &b_key) {
        return std::memcmp(&a, &b_key, sizeof(PsoKey)) < 0;
    });

    std::vector<uint8_t> compacted;
    compacted.reserve(sorted_keys.size() * 144u);
    for (const PsoKey &k : sorted_keys) {
        const DedupVal &dv = dedup.at(k);
        std::vector<uint8_t> rec = serialize_user_learned_record(k, dv.options_hash32, dv.attrs);
        compacted.insert(compacted.end(), rec.begin(), rec.end());
    }

    const void *out_ptr = compacted.empty() ? static_cast<const void *>("") : compacted.data();
    return dw8_atomic_write_file(file_path, out_ptr, compacted.size(),
                                 DW8_ATOMIC_REGENERABLE_CACHE) == 0;
}

bool load_user_learned_psos(AdrenoBackend &b, const char *prewarm_dir,
                            uint32_t expected_opt_hash32, bool strict_spv_opts) {
    if (!pso_user_learned_enabled()) return true;
    if (!prewarm_dir || !prewarm_dir[0]) return false;

    const fs::path dir(prewarm_dir);
    const fs::path ul_path = dir / kUserLearnedFileName;
    std::error_code ec;
    if (!fs::is_regular_file(ul_path, ec)) return true;

    std::vector<uint8_t> raw;
    if (!read_file_bytes(ul_path, raw)) return false;

    std::vector<LearnedEntry> entries;
    size_t valid_bytes = 0u;
    parse_user_learned_buffer(raw.data(), raw.size(), entries, valid_bytes);

    for (auto &ent : entries) {
        b.user_learned_loaded_records++;
        if (strict_spv_opts &&
            (ent.options_hash32 == 0u || ent.options_hash32 != expected_opt_hash32)) {
            continue;
        }
        if (b.phys_props.driverVersion != DW8_VK_DRIVER_VERSION &&
            (ent.key.depth_format == static_cast<uint32_t>(VK_FORMAT_D24_UNORM_S8_UINT) ||
             ent.key.depth_format == static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT)) &&
            ent.key.depth_format != static_cast<uint32_t>(b.depth_vk_fmt)) {
            ent.key.depth_format = static_cast<uint32_t>(b.depth_vk_fmt);
        }
        b.learned_pso_attrs[ent.key] = ent.attrs;
        auto pit = b.prewarm_pso_attrs.find(ent.key);
        if (pit == b.prewarm_pso_attrs.end()) {
            b.prewarm_pso_keys.push_back(ent.key);
            b.prewarm_pso_attrs[ent.key] = std::move(ent.attrs);
        } else if (pit->second.empty() && !ent.attrs.empty()) {
            pit->second = std::move(ent.attrs);
        }
    }

    const std::string write_dir = effective_prewarm_write_dir(b);
    const bool can_mutate_dir = !write_dir.empty() && same_directory_path(dir, fs::path(write_dir));

    if (valid_bytes < raw.size()) {
        const size_t bad_tail = raw.size() - valid_bytes;
        b.user_learned_bad_tail_truncations++;
        b.user_learned_bad_tail_bytes += bad_tail;
        std::fprintf(stderr,
                     "[vk_adreno] user_learned.dw8vk: recovered %zu valid records (%zu B), "
                     "truncating corrupted/incomplete tail (%zu B)\n",
                     entries.size(), valid_bytes, bad_tail);
        if (can_mutate_dir) {
            const void *prefix_ptr = (valid_bytes > 0u)
                                         ? static_cast<const void *>(raw.data())
                                         : static_cast<const void *>("");
            (void)dw8_atomic_write_file(ul_path.c_str(), prefix_ptr, valid_bytes,
                                        DW8_ATOMIC_REGENERABLE_CACHE);
        }
    }

    if (can_mutate_dir && valid_bytes > kUserLearnedCompactCap) {
        if (compact_user_learned_file_atomic(ul_path.c_str(), expected_opt_hash32)) {
            b.user_learned_compactions++;
        }
    }
    return true;
}

bool append_user_learned_pso_miss(AdrenoBackend &b, const PsoKey &key,
                                  const std::vector<VertexAttrDesc> &attrs) {
    if (!pso_user_learned_enabled() || b.in_pso_prewarm != 0) return false;

    auto lit = b.learned_pso_attrs.find(key);
    if (lit != b.learned_pso_attrs.end() && (!lit->second.empty() || attrs.empty())) {
        return false;
    }
    b.learned_pso_attrs[key] = attrs;
    if (b.prewarm_pso_attrs.find(key) == b.prewarm_pso_attrs.end()) {
        b.prewarm_pso_keys.push_back(key);
        b.prewarm_pso_attrs[key] = attrs;
    }

    const std::string write_dir = effective_prewarm_write_dir(b);
    if (write_dir.empty()) return false;

    std::error_code ec;
    fs::create_directories(write_dir, ec);
    const fs::path ul_path = fs::path(write_dir) / kUserLearnedFileName;

    uint32_t opt_hash32 = 0u;
    (void)make_runtime_spv_options(&opt_hash32);

    const std::vector<uint8_t> rec = serialize_user_learned_record(key, opt_hash32, attrs);
    const int fd = ::open(ul_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;

    const bool wrote = write_all_raw_fd(fd, rec.data(), rec.size());
    struct stat st{};
    const bool have_st = (::fstat(fd, &st) == 0);
    (void)::close(fd);
    if (!wrote) return false;

    b.user_learned_appended_records++;

    if (have_st && static_cast<size_t>(st.st_size) > kUserLearnedCompactCap) {
        if (compact_user_learned_file_atomic(ul_path.c_str(), opt_hash32)) {
            b.user_learned_compactions++;
        }
    }
    return true;
}

namespace {

struct SpvModuleBuildItem {
    SpvCacheKey key{};
    uint64_t    hash64 = 0ULL;
    uint32_t    is_ps = 0u;
    uint32_t    vs_out_loc_mask = 0u;
    uint32_t    ps_in_loc_mask = 0u;
    VkShaderModule existing_mod = VK_NULL_HANDLE;
    VkShaderModule built_mod = VK_NULL_HANDLE;
    std::vector<uint32_t> spv;
};

struct PsoCompileJob {
    PsoKey key{};
    VkShaderModule vs_mod = VK_NULL_HANDLE;
    VkShaderModule ps_mod = VK_NULL_HANDLE;
    std::vector<VertexAttrDesc> attrs;
};

struct PsoWorkerSharedCtx {
    AdrenoBackend *backend_ptr = nullptr;
    VkDispatch vk{};
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    const uint8_t *seed_cache_data = nullptr;
    size_t seed_cache_size = 0u;
    std::vector<SpvModuleBuildItem> *spv_items = nullptr;
    std::atomic<size_t> next_spv_idx{0};
    const std::vector<PsoCompileJob> *jobs = nullptr;
    std::vector<VkPipeline> *out_pipes = nullptr;
    std::vector<VkPipelineCache> *worker_caches = nullptr;
    std::atomic<size_t> next_job_idx{0};
    std::atomic<bool> saw_wd_exempt{false};
    std::atomic<bool> saw_out_of_lock{false};
};

struct PsoWorkerSlotArg {
    PsoWorkerSharedCtx *shared = nullptr;
    uint32_t worker_idx = 0u;
};

void *pso_spv_module_worker_entry(void *raw_arg) {
    auto *arg = static_cast<PsoWorkerSlotArg *>(raw_arg);
    PsoWorkerSharedCtx &ctx = *arg->shared;
#if defined(__linux__) || defined(__ANDROID__)
    char tname[16];
    std::snprintf(tname, sizeof(tname), "DW8_SpvMod%u", arg->worker_idx & 0xFu);
    (void)::pthread_setname_np(::pthread_self(), tname);
#endif
    widen_worker_cpu_affinity_for_prewarm();
    dw8_x28_ensure_base();

    auto &items = *ctx.spv_items;
    const size_t total = items.size();
    for (;;) {
        const size_t idx = ctx.next_spv_idx.fetch_add(1u, std::memory_order_relaxed);
        if (idx >= total) break;
        SpvModuleBuildItem &it = items[idx];
        if (it.existing_mod != VK_NULL_HANDLE || it.spv.empty()) continue;
        std::vector<uint32_t> opaque_ps;
        const uint32_t *code_ptr = it.spv.data();
        size_t code_words = it.spv.size();
        if (it.is_ps != 0u) {
            respv::Shader parsed;
            if (parsed.parse(it.spv.data(), it.spv.size() * sizeof(uint32_t), false) &&
                specialize_respv_ps_words(parsed, DW8_VK_ALPHA_DISABLED, 0u, opaque_ps) &&
                !opaque_ps.empty()) {
                code_ptr = opaque_ps.data();
                code_words = opaque_ps.size();
            }
        }
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = code_words * sizeof(uint32_t);
        smci.pCode = code_ptr;
        ctx.vk.pfn_vkCreateShaderModule(ctx.device, &smci, nullptr, &it.built_mod);
    }
    return nullptr;
}

void *pso_compile_worker_entry(void *raw_arg) {
    auto *arg = static_cast<PsoWorkerSlotArg *>(raw_arg);
    PsoWorkerSharedCtx &ctx = *arg->shared;
    const uint32_t wi = arg->worker_idx;
#if defined(__linux__) || defined(__ANDROID__)
    char tname[16];
    std::snprintf(tname, sizeof(tname), "DW8_PsoWrk%u", wi & 0xFu);
    (void)::pthread_setname_np(::pthread_self(), tname);
#endif
    widen_worker_cpu_affinity_for_prewarm();
    dw8_x28_ensure_base();

    if (wi == 0u) {
        const bool wd_ok = (dw8_watchdog_get_effective_exempt != nullptr)
                               ? ((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_PSO_PREWARM) != 0u)
                               : true;
        ctx.saw_wd_exempt.store(wd_ok, std::memory_order_relaxed);
        if (ctx.backend_ptr != nullptr) {
            const bool unlocked = ctx.backend_ptr->mtx.try_lock();
            if (unlocked) {
                ctx.backend_ptr->mtx.unlock();
            }
            ctx.saw_out_of_lock.store(unlocked, std::memory_order_relaxed);
        }
    }

    VkPipelineCache local_cache = VK_NULL_HANDLE;
    if (ctx.vk.pfn_vkCreatePipelineCache) {
        VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        pcci.initialDataSize = ctx.seed_cache_size;
        pcci.pInitialData = (ctx.seed_cache_size > 0u) ? ctx.seed_cache_data : nullptr;
        ctx.vk.pfn_vkCreatePipelineCache(ctx.device, &pcci, nullptr, &local_cache);
    }
    (*ctx.worker_caches)[wi] = local_cache;

    const auto &jobs = *ctx.jobs;
    auto &pipes = *ctx.out_pipes;
    const size_t total = jobs.size();
    uint32_t local_cnt = 0u;
    for (;;) {
        const size_t idx = ctx.next_job_idx.fetch_add(1u, std::memory_order_relaxed);
        if (idx >= total) break;
        const PsoCompileJob &job = jobs[idx];
        pipes[idx] = compile_graphics_pipeline_lockfree(
            ctx.vk, ctx.device, ctx.pipeline_layout, local_cache,
            job.key, job.vs_mod, job.ps_mod, job.attrs);
        if ((++local_cnt & 15u) == 0u && wi == 0u && dw8_watchdog_heartbeat) {
            dw8_watchdog_heartbeat(0);
        }
    }
    return nullptr;
}

} /* namespace */

void parallel_prewarm_psos(AdrenoBackend &b) {
    /* 1. Short lock: ensure main VkPipelineCache, build 6 builtin fullscreen PSOs,
     *    and snapshot uncompiled recipes + SPIR-V descriptors without holding b.mtx during compile. */
    VkDispatch vk_snap{};
    VkDevice dev_snap = VK_NULL_HANDLE;
    VkPipelineLayout layout_snap = VK_NULL_HANDLE;
    VkShaderModule b_vs_quad = VK_NULL_HANDLE;
    VkShaderModule b_vs_rhw = VK_NULL_HANDLE;
    VkShaderModule b_ps_copy = VK_NULL_HANDLE;
    VkShaderModule b_ps_ffp = VK_NULL_HANDLE;
    VkShaderModule b_ps_vcol = VK_NULL_HANDLE;
    VkShaderModule b_ps_white = VK_NULL_HANDLE;
    VkShaderModule b_ps_hexdof = VK_NULL_HANDLE;
    VkShaderModule b_ps_cas = VK_NULL_HANDLE;
    VkShaderModule b_ps_spatial_cr_cas = VK_NULL_HANDLE;
    VkShaderModule b_ps_gamma_lut = VK_NULL_HANDLE;

    bool strict_spv_opts = true;
    uint32_t prewarm_opt_hash32 = 0u;
    std::vector<SpvModuleBuildItem> spv_items;
    struct RawPsoCandidate {
        PsoKey key{};
        std::vector<VertexAttrDesc> attrs;
    };
    std::vector<RawPsoCandidate> raw_candidates;
    std::vector<uint8_t> seed_cache_blob;

    {
        std::lock_guard<std::recursive_mutex> lk(b.mtx);
        if (b.device == VK_NULL_HANDLE || b.pipeline_layout == VK_NULL_HANDLE) return;
        ensure_main_pipeline_cache_created(b);
        prewarm_builtin_only_locked(b);

        vk_snap = b.vk;
        dev_snap = b.device;
        layout_snap = b.pipeline_layout;
        b_vs_quad = b.builtin_vs_quad;
        b_vs_rhw = b.builtin_vs_rhw;
        b_ps_copy = b.builtin_ps_copy;
        b_ps_ffp = b.builtin_ps_ffp;
        b_ps_vcol = b.builtin_ps_vcol;
        b_ps_white = b.builtin_ps_white;
        b_ps_hexdof = b.builtin_ps_hexdof;
        b_ps_cas = b.builtin_ps_cas;
        b_ps_spatial_cr_cas = b.builtin_ps_spatial_cr_cas;
        b_ps_gamma_lut = b.builtin_ps_gamma_lut;

        strict_spv_opts = spv_strict_options_enabled();
        (void)make_runtime_spv_options(&prewarm_opt_hash32);

        spv_items.reserve(b.prewarm_spv.size());
        for (const auto &kv : b.prewarm_spv) {
            const CachedSpvEntry &ce = kv.second;
            if (ce.spv.empty() && ce.module == VK_NULL_HANDLE) continue;
            if (strict_spv_opts &&
                (ce.options_hash32 == 0u || ce.options_hash32 != prewarm_opt_hash32)) {
                continue;
            }
            SpvModuleBuildItem item{};
            item.key = kv.first;
            item.hash64 = ce.bytecode_hash64;
            item.is_ps = ce.is_ps;
            item.vs_out_loc_mask = ce.vs_out_loc_mask;
            item.ps_in_loc_mask = ce.ps_in_loc_mask;
            item.existing_mod = ce.module;
            if (ce.module == VK_NULL_HANDLE) {
                item.spv = ce.spv;
            }
            spv_items.push_back(std::move(item));
        }

        std::unordered_map<PsoKey, bool, PsoKeyHash> queued;
        queued.reserve(b.prewarm_pso_keys.size() + 8u);
        raw_candidates.reserve(b.prewarm_pso_keys.size());
        for (const PsoKey &k : b.prewarm_pso_keys) {
            if (b.pso_cache.find(k) != b.pso_cache.end()) continue;
            if (queued.find(k) != queued.end()) continue;
            auto ait = b.prewarm_pso_attrs.find(k);
            if (ait == b.prewarm_pso_attrs.end()) continue;
            queued[k] = true;
            raw_candidates.push_back(RawPsoCandidate{k, ait->second});
        }

        if (b.pso_cache_loaded_valid && !b.loaded_pipeline_cache_blob.empty()) {
            seed_cache_blob = b.loaded_pipeline_cache_blob;
        }
    }

    /* 2. Out-of-lock parallel phase wrapped in DW8_WD_EXEMPT_PSO_PREWARM */
    WatchdogPrewarmExemptGuard wd_guard;
    const uint32_t req_threads = resolve_pso_parallel_threads();

    size_t missing_spv_mods = 0u;
    for (const auto &it : spv_items) {
        if (it.existing_mod == VK_NULL_HANDLE && !it.spv.empty()) {
            missing_spv_mods++;
        }
    }

    /* 2a. Prepare read-only VkShaderModule lookup tables outside b.mtx */
    if (missing_spv_mods > 0u && vk_snap.pfn_vkCreateShaderModule) {
        const uint32_t spv_threads = std::min<uint32_t>(
            req_threads, static_cast<uint32_t>(std::max<size_t>(1u, missing_spv_mods)));
        if (spv_threads <= 1u) {
            for (auto &it : spv_items) {
                if (it.existing_mod != VK_NULL_HANDLE || it.spv.empty()) continue;
                std::vector<uint32_t> opaque_ps;
                const uint32_t *code_ptr = it.spv.data();
                size_t code_words = it.spv.size();
                if (it.is_ps != 0u) {
                    respv::Shader parsed;
                    if (parsed.parse(it.spv.data(), it.spv.size() * sizeof(uint32_t), false) &&
                        specialize_respv_ps_words(parsed, DW8_VK_ALPHA_DISABLED, 0u, opaque_ps) &&
                        !opaque_ps.empty()) {
                        code_ptr = opaque_ps.data();
                        code_words = opaque_ps.size();
                    }
                }
                VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smci.codeSize = code_words * sizeof(uint32_t);
                smci.pCode = code_ptr;
                vk_snap.pfn_vkCreateShaderModule(dev_snap, &smci, nullptr, &it.built_mod);
            }
        } else {
            PsoWorkerSharedCtx spv_ctx{};
            spv_ctx.vk = vk_snap;
            spv_ctx.device = dev_snap;
            spv_ctx.spv_items = &spv_items;
            std::vector<pthread_t> tids(spv_threads);
            std::vector<PsoWorkerSlotArg> args(spv_threads);
            std::vector<bool> started(spv_threads, false);
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            (void)pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
            for (uint32_t ti = 0u; ti < spv_threads; ++ti) {
                args[ti] = PsoWorkerSlotArg{&spv_ctx, ti};
                if (::pthread_create(&tids[ti], &attr, pso_spv_module_worker_entry, &args[ti]) == 0) {
                    started[ti] = true;
                } else {
                    pso_spv_module_worker_entry(&args[ti]);
                }
            }
            pthread_attr_destroy(&attr);
            for (uint32_t ti = 0u; ti < spv_threads; ++ti) {
                if (started[ti]) ::pthread_join(tids[ti], nullptr);
            }
        }
    }

    std::unordered_map<uint64_t, VkShaderModule> vs_mod_map;
    std::unordered_map<uint64_t, VkShaderModule> ps_mod_map;
    std::unordered_map<uint64_t, uint32_t> vs_out_mask_map;
    std::unordered_map<uint64_t, uint32_t> ps_in_mask_map;
    vs_mod_map.reserve(spv_items.size() + 4u);
    ps_mod_map.reserve(spv_items.size() + 12u);
    vs_out_mask_map.reserve(spv_items.size() + 4u);
    ps_in_mask_map.reserve(spv_items.size() + 12u);
    if (b_vs_quad != VK_NULL_HANDLE) { vs_mod_map[1ULL] = b_vs_quad; vs_out_mask_map[1ULL] = 0x04u; }
    if (b_vs_rhw  != VK_NULL_HANDLE) { vs_mod_map[3ULL] = b_vs_rhw;  vs_out_mask_map[3ULL] = 0x3Fu; }
    if (b_ps_copy != VK_NULL_HANDLE) { ps_mod_map[2ULL] = b_ps_copy; ps_in_mask_map[2ULL] = 0x04u; }
    if (b_ps_ffp  != VK_NULL_HANDLE) { ps_mod_map[4ULL] = b_ps_ffp;  ps_in_mask_map[4ULL] = 0x05u; }
    if (b_ps_vcol != VK_NULL_HANDLE) { ps_mod_map[5ULL] = b_ps_vcol; ps_in_mask_map[5ULL] = 0x01u; }
    if (b_ps_white != VK_NULL_HANDLE) { ps_mod_map[6ULL] = b_ps_white; ps_in_mask_map[6ULL] = 0x00u; }
    if (b_ps_hexdof != VK_NULL_HANDLE) { ps_mod_map[0xBEEF0001ULL] = b_ps_hexdof; ps_in_mask_map[0xBEEF0001ULL] = 0x04u; }
    if (b_ps_cas != VK_NULL_HANDLE) { ps_mod_map[0xBEEF0003ULL] = b_ps_cas; ps_in_mask_map[0xBEEF0003ULL] = 0x04u; }
    if (b_ps_spatial_cr_cas != VK_NULL_HANDLE) { ps_mod_map[0xBEEF0004ULL] = b_ps_spatial_cr_cas; ps_in_mask_map[0xBEEF0004ULL] = 0x04u; }
    if (b_ps_gamma_lut != VK_NULL_HANDLE) { ps_mod_map[0xBEEF0005ULL] = b_ps_gamma_lut; ps_in_mask_map[0xBEEF0005ULL] = 0x04u; }

    for (const auto &it : spv_items) {
        VkShaderModule mod = (it.existing_mod != VK_NULL_HANDLE) ? it.existing_mod : it.built_mod;
        if (mod == VK_NULL_HANDLE) continue;
        if (it.is_ps != 0u) {
            ps_mod_map.emplace(it.hash64, mod);
            ps_in_mask_map.emplace(it.hash64, it.ps_in_loc_mask);
        } else {
            vs_mod_map.emplace(it.hash64, mod);
            vs_out_mask_map.emplace(it.hash64, it.vs_out_loc_mask);
        }
    }

    const auto &ro_vs_map = vs_mod_map;
    const auto &ro_ps_map = ps_mod_map;

    std::vector<PsoCompileJob> jobs;
    jobs.reserve(raw_candidates.size());
    for (auto &cand : raw_candidates) {
        auto vit = ro_vs_map.find(cand.key.vs_hash);
        auto pit = ro_ps_map.find(cand.key.ps_hash);
        if (vit == ro_vs_map.end() || pit == ro_ps_map.end()) continue;
        if (vit->second == VK_NULL_HANDLE || pit->second == VK_NULL_HANDLE) continue;
        /* P1-4: Skip VS/PS stage interface mismatches (PS reads a Location that VS never outputs)
         * which Adreno 840's strict SPIR-V linker rejects with "Pipeline create failed". */
        auto vmi = vs_out_mask_map.find(cand.key.vs_hash);
        auto pmi = ps_in_mask_map.find(cand.key.ps_hash);
        if (vmi != vs_out_mask_map.end() && pmi != ps_in_mask_map.end() &&
            (pmi->second & ~vmi->second) != 0u) {
            continue;
        }
        jobs.push_back(PsoCompileJob{cand.key, vit->second, pit->second, std::move(cand.attrs)});
    }

    /* 2b. Parallel lock-free compilation into private per-worker VkPipelineCaches */
    const uint32_t eff_threads = jobs.empty()
                                     ? 1u
                                     : std::min<uint32_t>(req_threads, static_cast<uint32_t>(jobs.size()));
    std::vector<VkPipeline> compiled_pipes(jobs.size(), VK_NULL_HANDLE);
    std::vector<VkPipelineCache> worker_caches(eff_threads, VK_NULL_HANDLE);

    PsoWorkerSharedCtx ctx{};
    ctx.backend_ptr = &b;
    ctx.vk = vk_snap;
    ctx.device = dev_snap;
    ctx.pipeline_layout = layout_snap;
    ctx.seed_cache_data = seed_cache_blob.empty() ? nullptr : seed_cache_blob.data();
    ctx.seed_cache_size = seed_cache_blob.size();
    ctx.jobs = &jobs;
    ctx.out_pipes = &compiled_pipes;
    ctx.worker_caches = &worker_caches;

    const auto t0 = std::chrono::steady_clock::now();
    {
        std::vector<pthread_t> tids(eff_threads);
        std::vector<PsoWorkerSlotArg> args(eff_threads);
        std::vector<bool> started(eff_threads, false);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        (void)pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);

        for (uint32_t ti = 0u; ti < eff_threads; ++ti) {
            args[ti] = PsoWorkerSlotArg{&ctx, ti};
            if (::pthread_create(&tids[ti], &attr, pso_compile_worker_entry, &args[ti]) == 0) {
                started[ti] = true;
            } else {
                pso_compile_worker_entry(&args[ti]);
            }
        }
        pthread_attr_destroy(&attr);
        for (uint32_t ti = 0u; ti < eff_threads; ++ti) {
            if (started[ti]) ::pthread_join(tids[ti], nullptr);
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    /* 3. Short lock: vkMergePipelineCaches into main cache, publish modules & PSOs,
     *    and atomically persist self-healed .cache + .cache.meta if pending. */
    {
        std::lock_guard<std::recursive_mutex> lk(b.mtx);
        if (b.device == dev_snap && b.device != VK_NULL_HANDLE) {
            std::vector<VkPipelineCache> valid_wcaches;
            valid_wcaches.reserve(worker_caches.size());
            for (VkPipelineCache wc : worker_caches) {
                if (wc != VK_NULL_HANDLE) valid_wcaches.push_back(wc);
            }
            if (!valid_wcaches.empty() && b.pipeline_cache != VK_NULL_HANDLE &&
                b.vk.pfn_vkMergePipelineCaches) {
                b.vk.pfn_vkMergePipelineCaches(b.device, b.pipeline_cache,
                                               static_cast<uint32_t>(valid_wcaches.size()),
                                               valid_wcaches.data());
                b.pso_prewarm_merge_calls++;
            }
            for (VkPipelineCache wc : valid_wcaches) {
                if (b.vk.pfn_vkDestroyPipelineCache) {
                    b.vk.pfn_vkDestroyPipelineCache(b.device, wc, nullptr);
                }
            }

            for (auto &it : spv_items) {
                if (it.built_mod == VK_NULL_HANDLE) continue;
                auto sit = b.prewarm_spv.find(it.key);
                if (sit != b.prewarm_spv.end() && sit->second.module == VK_NULL_HANDLE) {
                    sit->second.module = it.built_mod;
                } else if (b.vk.pfn_vkDestroyShaderModule) {
                    b.vk.pfn_vkDestroyShaderModule(b.device, it.built_mod, nullptr);
                }
            }

            uint64_t published = 0ULL;
            for (size_t i = 0u; i < jobs.size(); ++i) {
                VkPipeline pipe = compiled_pipes[i];
                if (pipe == VK_NULL_HANDLE) continue;
                if (b.pso_cache.find(jobs[i].key) == b.pso_cache.end()) {
                    b.pso_cache[jobs[i].key] = pipe;
                    b.pso_attrs[jobs[i].key] = std::move(jobs[i].attrs);
                    published++;
                } else if (b.vk.pfn_vkDestroyPipeline) {
                    b.vk.pfn_vkDestroyPipeline(b.device, pipe, nullptr);
                }
            }

            b.loaded_pipeline_cache_blob.clear();
            b.loaded_pipeline_cache_blob.shrink_to_fit();

            b.pso_prewarm_last_threads = jobs.empty() ? req_threads : eff_threads;
            b.pso_prewarm_last_compiled = published;
            b.pso_prewarm_last_ms = compile_ms;
            b.pso_prewarm_last_wd_exempt = ctx.saw_wd_exempt.load(std::memory_order_relaxed);
            b.pso_prewarm_last_out_of_lock = ctx.saw_out_of_lock.load(std::memory_order_relaxed);
            b.telemetry.prewarm_pso_loaded = b.pso_cache.size();

            if (b.pso_cache_self_heal_pending) {
                const std::string wdir = effective_prewarm_write_dir(b);
                if (!wdir.empty()) {
                    (void)save_driver_pipeline_cache_6d_atomic(b, wdir.c_str(), prewarm_opt_hash32);
                }
            }
        }
    }
}

} /* namespace dw8::vk */
