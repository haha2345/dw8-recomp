/*
 * runtime/sim/y700_sim.h
 *
 * 4-Layer Offline Digital Twin for Lenovo Legion Y700 Gen 5 (TB323FU):
 *   - Layer 2: Adreno 840 Vulkan 1.4 contract enforcer (183 allowlist / 9 NO,
 *              Heap[2] 14.24 MiB & no MUTABLE_FORMAT + 0x0201 memTypeBits,
 *              QF[1] QFOT zero-Graphics-bit, 3040x1904 PPM dump)
 *   - Layer 3: Oryon 2+6 topology & sysfs mock, io_uring EACCES & <2GiB fault injection
 *   - Layer 4: Android SDK 36 lifecycle & <20 ms hot-recovery stress driver
 */
#ifndef DW8_Y700_SIM_H
#define DW8_Y700_SIM_H

#if defined(DW8_USE_Y700_SIM_KIT)
/* Host/WSL2 unified mode: delegate directly to y700-sim-kit/include/y700_sim.h */
#include <y700_sim.h>
#else

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_Y700_SIM_WIDTH                 3040u
#define DW8_Y700_SIM_HEIGHT                1904u
#define DW8_Y700_TILE_HEAP_BYTES           14929920ULL /* 14.24 MiB (Heap[2]) */
#define DW8_Y700_VK_DRIVER_VERSION         0x8034A01Fu
#define DW8_Y700_MEMTYPE_BITS_ATTACH_QCOM  0x0201u     /* Type[0] | Type[9] */

/* Exact Adreno 840 Vulkan 1.4.295 limits from y700_vkjson.json & y700_3k_vk_probe.txt */
#define DW8_Y700_MIN_UBO_OFFSET_ALIGN      256u
#define DW8_Y700_OPT_BUF_COPY_ALIGN        64u
#define DW8_Y700_MAX_UBO_RANGE             65536u
#define DW8_Y700_MAX_PUSH_CONST_BYTES      256u
#define DW8_Y700_MAX_BOUND_DESC_SETS       7u
#define DW8_Y700_MAX_FS_INPUT_COMPONENTS   112u
#define DW8_Y700_MAX_DYN_UBOS              32u
#define DW8_Y700_MAX_INPUT_ATTACHMENTS     8u
#define DW8_Y700_MAX_SINGLE_ALLOC_BYTES    0x40000000ULL /* 1 GiB */
#define DW8_Y700_SWAPCHAIN_MIN_IMAGES      5u
#define DW8_Y700_CORNER_RADIUS_PX          22u

/* Android 16 / Bionic / 12 GB RAM / AudioFlinger FastMixer constants */
#define DW8_Y700_BIONIC_WORKER_STACK_BYTES (1024u * 1024u) /* 1 MiB */
#define DW8_Y700_MAX_HOST_RSS_MB           4300.0
#define DW8_Y700_AUDIO_NATIVE_HZ           48000u
#define DW8_Y700_AUDIO_FAST_FRAMES         192u

/* VkImageAspectFlagBits & VkComponentSwizzle numeric constants */
#define DW8_Y700_VK_ASPECT_DEPTH_BIT       0x00000002u
#define DW8_Y700_VK_ASPECT_STENCIL_BIT     0x00000004u
#define DW8_Y700_VK_SWIZZLE_ONE            6u

/* Vulkan flag bit definitions matching Vulkan 1.4 / QCOM headers */
#define DW8_Y700_VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT  0x00000008u
#define DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT 0x00000010u
#define DW8_Y700_VK_IMAGE_USAGE_DS_ATTACHMENT_BIT    0x00000020u
#define DW8_Y700_VK_IMAGE_USAGE_TRANSIENT_BIT        0x00000040u
#define DW8_Y700_VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT 0x00000080u
#define DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM 0x08000000u

/* Graphics VkPipelineStageFlagBits2 bits forbidden on QF[1] -> QF[0] QFOT */
#define DW8_Y700_VK_STAGE2_ALL_GRAPHICS_MASK ( \
    (1ULL << 1)  /* DRAW_INDIRECT */ | \
    (1ULL << 2)  /* VERTEX_INPUT */ | \
    (1ULL << 3)  /* VERTEX_SHADER */ | \
    (1ULL << 4)  /* TESSELLATION_CONTROL_SHADER */ | \
    (1ULL << 5)  /* TESSELLATION_EVALUATION_SHADER */ | \
    (1ULL << 6)  /* GEOMETRY_SHADER */ | \
    (1ULL << 7)  /* FRAGMENT_SHADER */ | \
    (1ULL << 8)  /* EARLY_FRAGMENT_TESTS */ | \
    (1ULL << 9)  /* LATE_FRAGMENT_TESTS */ | \
    (1ULL << 10) /* COLOR_ATTACHMENT_OUTPUT */ | \
    (1ULL << 15) /* ALL_GRAPHICS */ | \
    (1ULL << 19) /* TASK_SHADER */ | \
    (1ULL << 20) /* MESH_SHADER */ | \
    (1ULL << 34) /* VERTEX_ATTRIBUTE_INPUT */ | \
    (1ULL << 38) /* PRE_RASTERIZATION_SHADERS */ )

typedef struct {
    uint32_t online_cpus;
    uint32_t prime_mask;
    uint32_t perf_mask;
    uint32_t silver_mask;
    uint32_t perf_max_khz;
    uint32_t prime_max_khz;
    uint32_t battery_temp_mc;
    uint32_t skin_front_mc;
    uint32_t skin_back_mc;
    uint32_t skin_user_mc;
    uint64_t power_uw;
} dw8_y700_sim_topo_t;

typedef enum {
    DW8_SIM_LC_CREATE = 0,
    DW8_SIM_LC_START,
    DW8_SIM_LC_RESUME,
    DW8_SIM_LC_SURFACE_CREATED,
    DW8_SIM_LC_PAUSE,
    DW8_SIM_LC_SURFACE_DESTROYED,
    DW8_SIM_LC_DEVICE_LOST,
    DW8_SIM_LC_HOT_RECOVER,
    DW8_SIM_LC_DESTROY
} dw8_y700_lifecycle_event_t;

typedef int (*dw8_y700_lifecycle_cb_t)(dw8_y700_lifecycle_event_t ev, void *user_data);

/* Lifecycle & configuration */
int      dw8_y700_sim_init(const char *allowlist_path);
void     dw8_y700_sim_reset(void);
int      dw8_y700_sim_is_enabled(void);
void     dw8_y700_sim_set_strict_abort(int enable);
uint32_t dw8_y700_sim_get_violation_count(void);

/* Layer 2: Vulkan contract enforcement */
int      dw8_y700_sim_load_allowlist(const char *path);
size_t   dw8_y700_sim_get_allowlist_count(void);
size_t   dw8_y700_sim_get_blocklist_count(void);
int      dw8_y700_sim_check_device_extension(const char *ext_name);
int      dw8_y700_sim_check_device_extensions(uint32_t count, const char *const *ext_names);

int      dw8_y700_sim_check_image_create(uint32_t flags, uint32_t usage,
                                         uint32_t format, uint32_t width, uint32_t height,
                                         uint32_t *out_simulated_mem_type_bits);
int      dw8_y700_sim_tile_heap_alloc(uint64_t bytes, uint32_t mem_type_index);
void     dw8_y700_sim_tile_heap_free(uint64_t bytes);
uint64_t dw8_y700_sim_tile_heap_used(void);

int      dw8_y700_sim_check_qfot_barrier(uint32_t src_qf, uint32_t dst_qf,
                                         uint64_t src_stage_mask, uint64_t dst_stage_mask);

/* Yellow-zone Adreno 840 limits & depthStencilSwizzleOneSupport=0 checks */
int      dw8_y700_sim_check_depth_view_swizzle(uint32_t aspect_mask,
                                               uint32_t swz_r, uint32_t swz_g,
                                               uint32_t swz_b, uint32_t swz_a);
int      dw8_y700_sim_check_pipeline_limits(uint32_t bound_sets, uint32_t push_const_bytes,
                                            uint32_t dyn_ubos, uint32_t fs_in_components);
int      dw8_y700_sim_check_ubo_slice(uint32_t offset, uint32_t range_bytes);
int      dw8_y700_sim_check_alloc_size(uint64_t alloc_bytes);

int      dw8_y700_sim_dump_ppm(const char *path_or_null, uint32_t width, uint32_t height,
                               const void *rgba8_pixels, uint32_t stride_bytes);

/* Layer 3: Oryon 2+6 topology, sysfs mock, FP FTZ/DAZ, RSS/stack budget, & fault injection */
int      dw8_y700_sim_get_topology(dw8_y700_sim_topo_t *out);
void     dw8_y700_sim_set_thermal_state(uint32_t battery_mc, uint32_t skin_mc, uint64_t power_uw);
void     dw8_y700_sim_set_bypass_charging(int enable);
int      dw8_y700_sim_read_sysfs(const char *sysfs_path, char *out_buf, size_t cap);
void     dw8_y700_sim_apply_thread_fp_env(void);
int      dw8_y700_sim_is_ftz_enabled(void);
int      dw8_y700_sim_check_rss_budget(double rss_mb);
size_t   dw8_y700_sim_get_worker_stack_size(void);
int      dw8_y700_sim_fault_io_uring(void);
int      dw8_y700_sim_check_guest_addr(uint64_t addr, uint64_t size);

/* Layer 4: SDK 36 lifecycle & hot-recovery stress test driver */
int      dw8_y700_sim_run_lifecycle_stress(dw8_y700_lifecycle_cb_t cb, void *user_data,
                                           uint32_t cycles, double *out_max_recovery_ms);

#ifdef __cplusplus
}
#endif

#endif /* DW8_USE_Y700_SIM_KIT */

#endif /* DW8_Y700_SIM_H */
