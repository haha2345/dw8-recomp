/*
 * runtime/vk_adreno/vk_pso_prewarm.h
 *
 * Phase B Milestone M2.4 (WP-B3 | P1-07, RT-02, RT-03, RT-06, RT-12):
 *   1. 6D driver .cache / .cache.meta fingerprint & OTA UUID-flip atomic self-heal
 *      (DW8_PSO_UUID_CHECK=1; strictly restricted to driver binary .cache/.cache.meta,
 *      keeping .dw8spv v2 and 64B "D8V2" PsoKey 100% frozen).
 *   2. Out-of-lock multi-threaded PSO precompilation (DW8_PSO_PARALLEL_THREADS,
 *      default min(8, online_cores)) with read-only VkShaderModule table,
 *      per-worker private VkPipelineCache, vkMergePipelineCaches, and
 *      DW8_WD_EXEMPT_PSO_PREWARM watchdog exemption.
 *   3. Incremental runtime-learned recipe log user_learned.dw8vk
 *      (DW8_PSO_USER_LEARNED=1, frozen 64B "D8V2" PsoKey + Castagnoli CRC32C,
 *      corrupted/truncated tail recovery, and >8 MiB atomic deduplicating compaction).
 */
#ifndef DW8_VK_PSO_PREWARM_H
#define DW8_VK_PSO_PREWARM_H

#include "vk_adreno_internal.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dw8::vk {

/* 6D .cache.meta binary header & schema constants (strictly for driver .cache/.cache.meta) */
constexpr uint32_t kPsoCacheMetaMagic     = 0x4D435038u; /* "8PCM" */
constexpr uint32_t kPsoCacheMetaFormatVer = 1u;
constexpr uint32_t kPsoCacheSixDimSchema  =
    (kPsoCacheMetaFormatVer << 16) | (DW8_SM3_EMITTER_SCHEMA_VER & 0xFFFFu);

struct Dw8PipelineCacheMeta {
    uint32_t magic;                  /* 0x4D435038 ("8PCM") */
    uint32_t schema_ver;             /* Dim 1: schema_ver */
    uint32_t vendorID;               /* Dim 2: VkPhysicalDeviceProperties::vendorID */
    uint32_t deviceID;               /* Dim 3: VkPhysicalDeviceProperties::deviceID */
    uint32_t driverVersion;          /* Dim 4: VkPhysicalDeviceProperties::driverVersion */
    uint8_t  pipelineCacheUUID[16];  /* Dim 5: VkPhysicalDeviceProperties::pipelineCacheUUID[16] */
    uint32_t options_hash32;         /* Dim 6: canonical SPV emitter options_hash32 */
    uint32_t crc32c;                 /* Castagnoli CRC32C of bytes [0 .. offsetof(crc32c)) */
};
static_assert(sizeof(Dw8PipelineCacheMeta) == 44, "Dw8PipelineCacheMeta must be 44 bytes");

/* user_learned.dw8vk record framing constants (frozen 64B "D8V2" PsoKey + CRC32C) */
constexpr uint32_t    kUserLearnedRecordMagic = 0x4C524E31u; /* "1NRL" / LRN1 */
constexpr uint32_t    kUserLearnedMaxAttrs    = 32u;
constexpr size_t      kUserLearnedCompactCap  = 8u * 1024u * 1024u; /* 8 MiB */
constexpr const char *kUserLearnedFileName    = "user_learned.dw8vk";

/* Exact variable-length record layout in user_learned.dw8vk:
 *   [0..3]                 uint32_t magic_rec       (0x4C524E31)
 *   [4..7]                 uint32_t total_bytes     (84 + attr_count * 20)
 *   [8..71]                PsoKey   key             ("D8V2" frozen 64-byte PsoKey)
 *   [72..75]               uint32_t options_hash32  (canonical SPV options_hash32)
 *   [76..79]               uint32_t attr_count      (0 .. 32)
 *   [80 .. 80+20*N-1]      VertexAttrDesc attrs[N]  (20 bytes each)
 *   [80+20*N .. 84+20*N-1] uint32_t crc32c          (Castagnoli CRC32C of [0 .. 80+20*N))
 */
struct Dw8UserLearnedRecPrefix {
    uint32_t magic_rec;
    uint32_t total_bytes;
    PsoKey   key;
    uint32_t options_hash32;
    uint32_t attr_count;
};
static_assert(sizeof(PsoKey) == 64, "PsoKey must remain frozen at 64 bytes (RT-06)");
static_assert(sizeof(VertexAttrDesc) == 20, "VertexAttrDesc must be 20 bytes");
static_assert(sizeof(Dw8UserLearnedRecPrefix) == 80, "Dw8UserLearnedRecPrefix must be 80 bytes");

/* Castagnoli CRC32C (polynomial 0x82F63B78, reflected) */
uint32_t pso_crc32c(const void *data, size_t len);

/* Runtime kill-switch queries (Spec 07 §5) */
bool     pso_uuid_check_enabled();
bool     pso_user_learned_enabled();
uint32_t resolve_pso_parallel_threads();

/* Resolve writable prewarm output directory (DW8_VK_SAVE_PREWARM_DIR if non-empty, else b.prewarm_dir) */
std::string effective_prewarm_write_dir(const AdrenoBackend &b);

/* 6D .cache / .cache.meta fingerprint verification, self-heal deletion, and atomic persistence */
Dw8PipelineCacheMeta build_expected_pipeline_cache_meta(const AdrenoBackend &b,
                                                        uint32_t expected_opt_hash32);
bool verify_pipeline_cache_6d(const Dw8PipelineCacheMeta &expected,
                              const void *cache_bytes, size_t cache_len,
                              const void *meta_bytes, size_t meta_len);
bool load_driver_pipeline_cache_6d(AdrenoBackend &b, const char *prewarm_dir,
                                   uint32_t expected_opt_hash32);
bool ensure_main_pipeline_cache_created(AdrenoBackend &b);
bool save_driver_pipeline_cache_6d_atomic(AdrenoBackend &b, const char *prewarm_dir,
                                          uint32_t expected_opt_hash32);

/* user_learned.dw8vk load (with bad-tail truncation recovery), runtime append, and >8 MiB atomic compaction */
std::vector<uint8_t> serialize_user_learned_record(const PsoKey &key,
                                                   uint32_t options_hash32,
                                                   const std::vector<VertexAttrDesc> &attrs);
bool load_user_learned_psos(AdrenoBackend &b, const char *prewarm_dir,
                            uint32_t expected_opt_hash32, bool strict_spv_opts);
bool append_user_learned_pso_miss(AdrenoBackend &b, const PsoKey &key,
                                  const std::vector<VertexAttrDesc> &attrs);
bool compact_user_learned_file_atomic(const char *file_path, uint32_t fallback_opt_hash32);

/* Out-of-lock parallel PSO precompilation (private VkPipelineCache per worker + vkMergePipelineCaches) */
void parallel_prewarm_psos(AdrenoBackend &b);

} /* namespace dw8::vk */

#endif /* DW8_VK_PSO_PREWARM_H */
