/*
 * runtime/sim/y700_sim.c
 *
 * 4-Layer Offline Digital Twin for Lenovo Legion Y700 Gen 5 (TB323FU).
 */
#define _POSIX_C_SOURCE 200809L

#include "y700_sim.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DW8_Y700_MAX_EXTS 256u
#define DW8_Y700_MAX_NO   64u

static const char *const k_builtin_allow_183[183] = {
    "VK_ANDROID_external_format_resolve",
    "VK_ANDROID_external_memory_android_hardware_buffer",
    "VK_ARM_data_graph",
    "VK_ARM_tensors",
    "VK_EXT_4444_formats",
    "VK_EXT_astc_decode_mode",
    "VK_EXT_blend_operation_advanced",
    "VK_EXT_border_color_swizzle",
    "VK_EXT_calibrated_timestamps",
    "VK_EXT_color_write_enable",
    "VK_EXT_conditional_rendering",
    "VK_EXT_conservative_rasterization",
    "VK_EXT_custom_border_color",
    "VK_EXT_depth_clamp_zero_one",
    "VK_EXT_depth_clip_control",
    "VK_EXT_depth_clip_enable",
    "VK_EXT_depth_range_unrestricted",
    "VK_EXT_descriptor_buffer",
    "VK_EXT_descriptor_indexing",
    "VK_EXT_device_address_binding_report",
    "VK_EXT_device_fault",
    "VK_EXT_device_memory_report",
    "VK_EXT_extended_dynamic_state",
    "VK_EXT_extended_dynamic_state2",
    "VK_EXT_external_memory_acquire_unmodified",
    "VK_EXT_external_memory_dma_buf",
    "VK_EXT_filter_cubic",
    "VK_EXT_fragment_density_map",
    "VK_EXT_fragment_density_map2",
    "VK_EXT_global_priority",
    "VK_EXT_global_priority_query",
    "VK_EXT_graphics_pipeline_library",
    "VK_EXT_hdr_metadata",
    "VK_EXT_host_image_copy",
    "VK_EXT_host_query_reset",
    "VK_EXT_image_2d_view_of_3d",
    "VK_EXT_image_compression_control",
    "VK_EXT_image_compression_control_swapchain",
    "VK_EXT_image_robustness",
    "VK_EXT_image_view_min_lod",
    "VK_EXT_index_type_uint8",
    "VK_EXT_inline_uniform_block",
    "VK_EXT_line_rasterization",
    "VK_EXT_load_store_op_none",
    "VK_EXT_map_memory_placed",
    "VK_EXT_mesh_shader",
    "VK_EXT_multi_draw",
    "VK_EXT_multisampled_render_to_single_sampled",
    "VK_EXT_mutable_descriptor_type",
    "VK_EXT_pipeline_creation_cache_control",
    "VK_EXT_pipeline_creation_feedback",
    "VK_EXT_pipeline_protected_access",
    "VK_EXT_pipeline_robustness",
    "VK_EXT_primitive_topology_list_restart",
    "VK_EXT_primitives_generated_query",
    "VK_EXT_private_data",
    "VK_EXT_provoking_vertex",
    "VK_EXT_queue_family_foreign",
    "VK_EXT_rasterization_order_attachment_access",
    "VK_EXT_robustness2",
    "VK_EXT_sample_locations",
    "VK_EXT_sampler_filter_minmax",
    "VK_EXT_scalar_block_layout",
    "VK_EXT_separate_stencil_usage",
    "VK_EXT_shader_atomic_float",
    "VK_EXT_shader_demote_to_helper_invocation",
    "VK_EXT_shader_image_atomic_int64",
    "VK_EXT_shader_module_identifier",
    "VK_EXT_shader_stencil_export",
    "VK_EXT_shader_subgroup_ballot",
    "VK_EXT_shader_subgroup_vote",
    "VK_EXT_shader_viewport_index_layer",
    "VK_EXT_subgroup_size_control",
    "VK_EXT_subpass_merge_feedback",
    "VK_EXT_swapchain_maintenance1",
    "VK_EXT_texel_buffer_alignment",
    "VK_EXT_texture_compression_astc_hdr",
    "VK_EXT_tooling_info",
    "VK_EXT_transform_feedback",
    "VK_EXT_vertex_attribute_divisor",
    "VK_EXT_vertex_input_dynamic_state",
    "VK_GOOGLE_display_timing",
    "VK_IMG_filter_cubic",
    "VK_KHR_16bit_storage",
    "VK_KHR_8bit_storage",
    "VK_KHR_acceleration_structure",
    "VK_KHR_bind_memory2",
    "VK_KHR_buffer_device_address",
    "VK_KHR_calibrated_timestamps",
    "VK_KHR_compute_shader_derivatives",
    "VK_KHR_cooperative_matrix",
    "VK_KHR_copy_commands2",
    "VK_KHR_create_renderpass2",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_deferred_host_operations",
    "VK_KHR_depth_stencil_resolve",
    "VK_KHR_descriptor_update_template",
    "VK_KHR_device_group",
    "VK_KHR_draw_indirect_count",
    "VK_KHR_driver_properties",
    "VK_KHR_dynamic_rendering",
    "VK_KHR_dynamic_rendering_local_read",
    "VK_KHR_external_fence",
    "VK_KHR_external_fence_fd",
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_fd",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_fd",
    "VK_KHR_format_feature_flags2",
    "VK_KHR_fragment_shading_rate",
    "VK_KHR_get_memory_requirements2",
    "VK_KHR_global_priority",
    "VK_KHR_image_format_list",
    "VK_KHR_imageless_framebuffer",
    "VK_KHR_incremental_present",
    "VK_KHR_index_type_uint8",
    "VK_KHR_line_rasterization",
    "VK_KHR_load_store_op_none",
    "VK_KHR_maintenance1",
    "VK_KHR_maintenance2",
    "VK_KHR_maintenance3",
    "VK_KHR_maintenance4",
    "VK_KHR_maintenance5",
    "VK_KHR_maintenance6",
    "VK_KHR_maintenance7",
    "VK_KHR_map_memory2",
    "VK_KHR_multiview",
    "VK_KHR_pipeline_binary",
    "VK_KHR_pipeline_executable_properties",
    "VK_KHR_pipeline_library",
    "VK_KHR_push_descriptor",
    "VK_KHR_ray_query",
    "VK_KHR_ray_tracing_maintenance1",
    "VK_KHR_ray_tracing_pipeline",
    "VK_KHR_ray_tracing_position_fetch",
    "VK_KHR_relaxed_block_layout",
    "VK_KHR_sampler_mirror_clamp_to_edge",
    "VK_KHR_sampler_ycbcr_conversion",
    "VK_KHR_separate_depth_stencil_layouts",
    "VK_KHR_shader_atomic_int64",
    "VK_KHR_shader_clock",
    "VK_KHR_shader_draw_parameters",
    "VK_KHR_shader_expect_assume",
    "VK_KHR_shader_float16_int8",
    "VK_KHR_shader_float_controls",
    "VK_KHR_shader_float_controls2",
    "VK_KHR_shader_integer_dot_product",
    "VK_KHR_shader_maximal_reconvergence",
    "VK_KHR_shader_non_semantic_info",
    "VK_KHR_shader_quad_control",
    "VK_KHR_shader_subgroup_extended_types",
    "VK_KHR_shader_subgroup_rotate",
    "VK_KHR_shader_subgroup_uniform_control_flow",
    "VK_KHR_shader_terminate_invocation",
    "VK_KHR_shared_presentable_image",
    "VK_KHR_spirv_1_4",
    "VK_KHR_storage_buffer_storage_class",
    "VK_KHR_swapchain",
    "VK_KHR_swapchain_mutable_format",
    "VK_KHR_synchronization2",
    "VK_KHR_timeline_semaphore",
    "VK_KHR_uniform_buffer_standard_layout",
    "VK_KHR_variable_pointers",
    "VK_KHR_vertex_attribute_divisor",
    "VK_KHR_vulkan_memory_model",
    "VK_KHR_workgroup_memory_explicit_layout",
    "VK_KHR_zero_initialize_workgroup_memory",
    "VK_NV_optical_flow",
    "VK_QCOM_data_graph_model",
    "VK_QCOM_filter_cubic_weights",
    "VK_QCOM_fragment_density_map_offset",
    "VK_QCOM_image_processing",
    "VK_QCOM_image_processing2",
    "VK_QCOM_multiview_per_view_render_areas",
    "VK_QCOM_multiview_per_view_viewports",
    "VK_QCOM_render_pass_shader_resolve",
    "VK_QCOM_render_pass_store_ops",
    "VK_QCOM_render_pass_transform",
    "VK_QCOM_rotated_copy_commands",
    "VK_QCOM_tile_memory_heap",
    "VK_QCOM_tile_properties",
    "VK_QCOM_tile_shading",
    "VK_QCOM_ycbcr_degamma"
};

static const char *const k_builtin_block_9[9] = {
    "VK_EXT_shader_object",
    "VK_KHR_swapchain_maintenance1",
    "VK_EXT_present_timing",
    "VK_KHR_present_wait",
    "VK_KHR_present_wait2",
    "VK_EXT_extended_dynamic_state3",
    "VK_KHR_maintenance8",
    "VK_EXT_attachment_feedback_loop_layout",
    "VK_KHR_unified_image_layouts"
};

static pthread_mutex_t g_sim_mtx = PTHREAD_MUTEX_INITIALIZER;
static int      g_sim_initialized = 0;
static int      g_sim_enabled = 0;
static int      g_strict_abort = 1;
static int      g_bypass_charging = 0;
static uint32_t g_violation_count = 0;
static uint64_t g_tile_heap_used = 0;

static char     g_allow_exts[DW8_Y700_MAX_EXTS][96];
static size_t   g_allow_count = 0;
static char     g_block_exts[DW8_Y700_MAX_NO][96];
static size_t   g_block_count = 0;

static dw8_y700_sim_topo_t g_topo = {
    .online_cpus     = 8u,
    .prime_mask      = 0xC0u,
    .perf_mask       = 0x3Fu,
    .silver_mask     = 0x00u,
    .perf_max_khz    = 3628800u,
    .prime_max_khz   = 4608000u,
    .battery_temp_mc = 25900u,
    .skin_front_mc   = 29537u,
    .skin_back_mc    = 29935u,
    .skin_user_mc    = 29935u,
    .power_uw        = 4500000ULL
};

static int env_truthy(const char *s) {
    return (s && s[0] && strcmp(s, "0") != 0) ? 1 : 0;
}

static void load_builtin_lists_locked(void) {
    g_allow_count = 183u;
    for (size_t i = 0; i < 183u; ++i) {
        snprintf(g_allow_exts[i], sizeof(g_allow_exts[i]), "%s", k_builtin_allow_183[i]);
    }
    g_block_count = 9u;
    for (size_t i = 0; i < 9u; ++i) {
        snprintf(g_block_exts[i], sizeof(g_block_exts[i]), "%s", k_builtin_block_9[i]);
    }
}

static int load_allowlist_locked(const char *path) {
    if (!path || !path[0]) {
        load_builtin_lists_locked();
        return 0;
    }
    FILE *fp = fopen(path, "r");
    if (!fp) {
        load_builtin_lists_locked();
        return -1;
    }
    size_t ac = 0, bc = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        char kind[16] = {0}, name[96] = {0};
        if (sscanf(p, "%15s %95s", kind, name) != 2) continue;
        if (strcmp(kind, "ALLOW") == 0 && ac < DW8_Y700_MAX_EXTS) {
            snprintf(g_allow_exts[ac++], sizeof(g_allow_exts[0]), "%s", name);
        } else if (strcmp(kind, "NO") == 0 && bc < DW8_Y700_MAX_NO) {
            snprintf(g_block_exts[bc++], sizeof(g_block_exts[0]), "%s", name);
        }
    }
    fclose(fp);
    if (ac == 0u) {
        load_builtin_lists_locked();
        return -1;
    }
    g_allow_count = ac;
    g_block_count = bc;
    return 0;
}

static void ensure_init_locked(void) {
    if (g_sim_initialized) return;
    g_sim_initialized = 1;
    g_sim_enabled = env_truthy(getenv("DW8_Y700_SIM"));
    if (env_truthy(getenv("DW8_Y700_SIM_NO_ABORT"))) {
        g_strict_abort = 0;
    }
    g_bypass_charging = env_truthy(getenv("DW8_Y700_SIM_BYPASS_CHARGING"));
    const char *path = getenv("DW8_Y700_SIM_ALLOWLIST");
    if (!path || !path[0]) {
        path = "tools/sim/y700_vk_allowlist.txt";
    }
    (void)load_allowlist_locked(path);
}

static void record_violation_locked(const char *msg) {
    ++g_violation_count;
    fprintf(stderr, "[DW8_Y700_SIM VIOLATION #%u] %s\n", g_violation_count, msg);
    if (g_sim_enabled && g_strict_abort) {
        fflush(stderr);
        abort();
    }
}

int dw8_y700_sim_init(const char *allowlist_path) {
    pthread_mutex_lock(&g_sim_mtx);
    g_sim_initialized = 1;
    g_sim_enabled = env_truthy(getenv("DW8_Y700_SIM"));
    if (env_truthy(getenv("DW8_Y700_SIM_NO_ABORT"))) {
        g_strict_abort = 0;
    }
    g_bypass_charging = env_truthy(getenv("DW8_Y700_SIM_BYPASS_CHARGING"));
    int rc = load_allowlist_locked(allowlist_path);
    pthread_mutex_unlock(&g_sim_mtx);
    return rc;
}

void dw8_y700_sim_reset(void) {
    pthread_mutex_lock(&g_sim_mtx);
    g_violation_count = 0u;
    g_tile_heap_used = 0ULL;
    g_strict_abort = env_truthy(getenv("DW8_Y700_SIM_NO_ABORT")) ? 0 : 1;
    g_sim_enabled = env_truthy(getenv("DW8_Y700_SIM"));
    g_bypass_charging = env_truthy(getenv("DW8_Y700_SIM_BYPASS_CHARGING"));
    g_topo.battery_temp_mc = 25900u;
    g_topo.skin_front_mc   = 29537u;
    g_topo.skin_back_mc    = 29935u;
    g_topo.skin_user_mc    = 29935u;
    g_topo.power_uw        = 4500000ULL;
    pthread_mutex_unlock(&g_sim_mtx);
}

int dw8_y700_sim_is_enabled(void) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    int en = g_sim_enabled;
    pthread_mutex_unlock(&g_sim_mtx);
    return en;
}

void dw8_y700_sim_set_strict_abort(int enable) {
    pthread_mutex_lock(&g_sim_mtx);
    g_strict_abort = enable ? 1 : 0;
    pthread_mutex_unlock(&g_sim_mtx);
}

uint32_t dw8_y700_sim_get_violation_count(void) {
    pthread_mutex_lock(&g_sim_mtx);
    uint32_t v = g_violation_count;
    pthread_mutex_unlock(&g_sim_mtx);
    return v;
}

int dw8_y700_sim_load_allowlist(const char *path) {
    pthread_mutex_lock(&g_sim_mtx);
    g_sim_initialized = 1;
    int rc = load_allowlist_locked(path);
    pthread_mutex_unlock(&g_sim_mtx);
    return rc;
}

size_t dw8_y700_sim_get_allowlist_count(void) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    size_t n = g_allow_count;
    pthread_mutex_unlock(&g_sim_mtx);
    return n;
}

size_t dw8_y700_sim_get_blocklist_count(void) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    size_t n = g_block_count;
    pthread_mutex_unlock(&g_sim_mtx);
    return n;
}

int dw8_y700_sim_check_device_extension(const char *ext_name) {
    if (!ext_name || !ext_name[0]) return -1;
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();

    for (size_t i = 0; i < g_block_count; ++i) {
        if (strcmp(g_block_exts[i], ext_name) == 0) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Forbidden NO-list Vulkan extension requested: %s", ext_name);
            record_violation_locked(msg);
            pthread_mutex_unlock(&g_sim_mtx);
            return -1;
        }
    }
    for (size_t i = 0; i < g_allow_count; ++i) {
        if (strcmp(g_allow_exts[i], ext_name) == 0) {
            pthread_mutex_unlock(&g_sim_mtx);
            return 0;
        }
    }

    char msg[192];
    snprintf(msg, sizeof(msg), "Unlisted Vulkan device extension not in Y700 183-ext allowlist: %s", ext_name);
    record_violation_locked(msg);
    pthread_mutex_unlock(&g_sim_mtx);
    return -1;
}

int dw8_y700_sim_check_device_extensions(uint32_t count, const char *const *ext_names) {
    if (count > 0u && !ext_names) return -1;
    int rc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (dw8_y700_sim_check_device_extension(ext_names[i]) != 0) {
            rc = -1;
        }
    }
    return rc;
}

int dw8_y700_sim_check_image_create(uint32_t flags, uint32_t usage,
                                    uint32_t format, uint32_t width, uint32_t height,
                                    uint32_t *out_simulated_mem_type_bits) {
    (void)format;
    (void)width;
    (void)height;
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();

    if ((flags & DW8_Y700_VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
        (usage & DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM)) {
        record_violation_locked("VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT combined with VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM");
        pthread_mutex_unlock(&g_sim_mtx);
        return -1;
    }

    if (out_simulated_mem_type_bits) {
        const uint32_t attach_mask =
            DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            DW8_Y700_VK_IMAGE_USAGE_DS_ATTACHMENT_BIT |
            DW8_Y700_VK_IMAGE_USAGE_TRANSIENT_BIT |
            DW8_Y700_VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
            DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM;
        if ((usage & attach_mask) != 0u &&
            ((usage & DW8_Y700_VK_IMAGE_USAGE_TRANSIENT_BIT) != 0u ||
             (usage & DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) != 0u)) {
            /* Match Adreno 840 probe: memoryTypeBits = 0x0201 [Type 0, Type 9] (NOT Type 10) */
            *out_simulated_mem_type_bits = DW8_Y700_MEMTYPE_BITS_ATTACH_QCOM;
        } else {
            *out_simulated_mem_type_bits = 0x0001u;
        }
    }

    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

int dw8_y700_sim_tile_heap_alloc(uint64_t bytes, uint32_t mem_type_index) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (mem_type_index == 10u) {
        if (g_tile_heap_used + bytes > DW8_Y700_TILE_HEAP_BYTES) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "Heap[2] tile memory overflow: used=%llu + req=%llu > %llu bytes",
                     (unsigned long long)g_tile_heap_used,
                     (unsigned long long)bytes,
                     (unsigned long long)DW8_Y700_TILE_HEAP_BYTES);
            record_violation_locked(msg);
            pthread_mutex_unlock(&g_sim_mtx);
            return -1;
        }
        g_tile_heap_used += bytes;
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

void dw8_y700_sim_tile_heap_free(uint64_t bytes) {
    pthread_mutex_lock(&g_sim_mtx);
    if (bytes >= g_tile_heap_used) {
        g_tile_heap_used = 0ULL;
    } else {
        g_tile_heap_used -= bytes;
    }
    pthread_mutex_unlock(&g_sim_mtx);
}

uint64_t dw8_y700_sim_tile_heap_used(void) {
    pthread_mutex_lock(&g_sim_mtx);
    uint64_t v = g_tile_heap_used;
    pthread_mutex_unlock(&g_sim_mtx);
    return v;
}

int dw8_y700_sim_check_qfot_barrier(uint32_t src_qf, uint32_t dst_qf,
                                    uint64_t src_stage_mask, uint64_t dst_stage_mask) {
    (void)dst_stage_mask;
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (src_qf == 1u && dst_qf == 0u) {
        if ((src_stage_mask & DW8_Y700_VK_STAGE2_ALL_GRAPHICS_MASK) != 0ULL) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "QF[1]->QF[0] QFOT barrier has forbidden Graphics stage bit(s): 0x%llx",
                     (unsigned long long)(src_stage_mask & DW8_Y700_VK_STAGE2_ALL_GRAPHICS_MASK));
            record_violation_locked(msg);
            pthread_mutex_unlock(&g_sim_mtx);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

int dw8_y700_sim_check_depth_view_swizzle(uint32_t aspect_mask,
                                          uint32_t swz_r, uint32_t swz_g,
                                          uint32_t swz_b, uint32_t swz_a) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if ((aspect_mask & (DW8_Y700_VK_ASPECT_DEPTH_BIT | DW8_Y700_VK_ASPECT_STENCIL_BIT)) != 0u) {
        if (swz_r == DW8_Y700_VK_SWIZZLE_ONE || swz_g == DW8_Y700_VK_SWIZZLE_ONE ||
            swz_b == DW8_Y700_VK_SWIZZLE_ONE || swz_a == DW8_Y700_VK_SWIZZLE_ONE) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "Adreno 840 depthStencilSwizzleOneSupport==0 violation: aspect=0x%x swz=(%u,%u,%u,%u)",
                     aspect_mask, swz_r, swz_g, swz_b, swz_a);
            record_violation_locked(msg);
            pthread_mutex_unlock(&g_sim_mtx);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

int dw8_y700_sim_check_pipeline_limits(uint32_t bound_sets, uint32_t push_const_bytes,
                                       uint32_t dyn_ubos, uint32_t fs_in_components) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    int rc = 0;
    if (bound_sets > DW8_Y700_MAX_BOUND_DESC_SETS) {
        char msg[160];
        snprintf(msg, sizeof(msg), "maxBoundDescriptorSets exceeded: %u > %u",
                 bound_sets, DW8_Y700_MAX_BOUND_DESC_SETS);
        record_violation_locked(msg);
        rc = -1;
    }
    if (push_const_bytes > DW8_Y700_MAX_PUSH_CONST_BYTES) {
        char msg[160];
        snprintf(msg, sizeof(msg), "maxPushConstantsSize exceeded: %u > %u",
                 push_const_bytes, DW8_Y700_MAX_PUSH_CONST_BYTES);
        record_violation_locked(msg);
        rc = -1;
    }
    if (dyn_ubos > DW8_Y700_MAX_DYN_UBOS) {
        char msg[160];
        snprintf(msg, sizeof(msg), "maxDescriptorSetUniformBuffersDynamic exceeded: %u > %u",
                 dyn_ubos, DW8_Y700_MAX_DYN_UBOS);
        record_violation_locked(msg);
        rc = -1;
    }
    if (fs_in_components > DW8_Y700_MAX_FS_INPUT_COMPONENTS) {
        char msg[160];
        snprintf(msg, sizeof(msg), "maxFragmentInputComponents exceeded: %u > %u",
                 fs_in_components, DW8_Y700_MAX_FS_INPUT_COMPONENTS);
        record_violation_locked(msg);
        rc = -1;
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return rc;
}

int dw8_y700_sim_check_ubo_slice(uint32_t offset, uint32_t range_bytes) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    int rc = 0;
    if ((offset & (DW8_Y700_MIN_UBO_OFFSET_ALIGN - 1u)) != 0u) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "UBO offset %u not aligned to Adreno 840 minUniformBufferOffsetAlignment=%u",
                 offset, DW8_Y700_MIN_UBO_OFFSET_ALIGN);
        record_violation_locked(msg);
        rc = -1;
    }
    if (range_bytes > DW8_Y700_MAX_UBO_RANGE) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "UBO range %u exceeds Adreno 840 maxUniformBufferRange=%u",
                 range_bytes, DW8_Y700_MAX_UBO_RANGE);
        record_violation_locked(msg);
        rc = -1;
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return rc;
}

int dw8_y700_sim_check_alloc_size(uint64_t alloc_bytes) {
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (alloc_bytes > DW8_Y700_MAX_SINGLE_ALLOC_BYTES) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "vkAllocateMemory size %llu exceeds Adreno 840 maxMemoryAllocationSize=%llu",
                 (unsigned long long)alloc_bytes,
                 (unsigned long long)DW8_Y700_MAX_SINGLE_ALLOC_BYTES);
        record_violation_locked(msg);
        pthread_mutex_unlock(&g_sim_mtx);
        return -1;
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

int dw8_y700_sim_dump_ppm(const char *path_or_null, uint32_t width, uint32_t height,
                          const void *rgba8_pixels, uint32_t stride_bytes) {
    const char *path = path_or_null;
    if (!path || !path[0]) {
        path = getenv("DW8_Y700_SIM_DUMP_FRAME");
    }
    if (!path || !path[0] || !rgba8_pixels || width == 0u || height == 0u) {
        return -1;
    }
    if (stride_bytes < width * 4u) {
        return -1;
    }

    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (g_sim_enabled && !env_truthy(getenv("DW8_Y700_SIM_ALLOW_ANY_RES"))) {
        if (width != DW8_Y700_SIM_WIDTH || height != DW8_Y700_SIM_HEIGHT) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "Golden frame resolution %ux%u != Y700 native %ux%u",
                     width, height, DW8_Y700_SIM_WIDTH, DW8_Y700_SIM_HEIGHT);
            record_violation_locked(msg);
            pthread_mutex_unlock(&g_sim_mtx);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_sim_mtx);

    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;

    fprintf(fp, "P6\n%u %u\n255\n", width, height);
    uint8_t *row_rgb = (uint8_t *)malloc((size_t)width * 3u);
    if (!row_rgb) {
        fclose(fp);
        return -1;
    }

    const uint8_t *src = (const uint8_t *)rgba8_pixels;
    int write_ok = 1;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *srow = src + (size_t)y * (size_t)stride_bytes;
        for (uint32_t x = 0; x < width; ++x) {
            row_rgb[x * 3u + 0u] = srow[x * 4u + 0u];
            row_rgb[x * 3u + 1u] = srow[x * 4u + 1u];
            row_rgb[x * 3u + 2u] = srow[x * 4u + 2u];
        }
        if (fwrite(row_rgb, 1u, (size_t)width * 3u, fp) != (size_t)width * 3u) {
            write_ok = 0;
            break;
        }
    }
    free(row_rgb);
    if (fclose(fp) != 0) write_ok = 0;
    return write_ok ? 0 : -1;
}

int dw8_y700_sim_get_topology(dw8_y700_sim_topo_t *out) {
    if (!out) return -1;
    const char *topo_env = getenv("DW8_Y700_SIM_TOPO");
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (topo_env && topo_env[0] && strcmp(topo_env, "oryon_2p6") != 0) {
        pthread_mutex_unlock(&g_sim_mtx);
        return -1;
    }
    *out = g_topo;
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

void dw8_y700_sim_set_thermal_state(uint32_t battery_mc, uint32_t skin_mc, uint64_t power_uw) {
    pthread_mutex_lock(&g_sim_mtx);
    g_topo.battery_temp_mc = battery_mc;
    g_topo.skin_front_mc   = skin_mc;
    g_topo.skin_back_mc    = skin_mc;
    g_topo.skin_user_mc    = skin_mc;
    g_topo.power_uw        = power_uw;
    pthread_mutex_unlock(&g_sim_mtx);
}

void dw8_y700_sim_set_bypass_charging(int enable) {
    pthread_mutex_lock(&g_sim_mtx);
    g_bypass_charging = enable ? 1 : 0;
    pthread_mutex_unlock(&g_sim_mtx);
}

int dw8_y700_sim_read_sysfs(const char *sysfs_path, char *out_buf, size_t cap) {
    if (!sysfs_path || !out_buf || cap == 0u) return -1;
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();

    /* Exact SELinux EACCES / ENOENT paths observed on physical Y700 Gen 5 (TB323FU) */
    if (strncmp(sysfs_path, "/sys/class/power_supply/usb", 27) == 0 ||
        strncmp(sysfs_path, "/sys/class/power_supply/wireless", 32) == 0 ||
        strcmp(sysfs_path, "/sys/class/kgsl/kgsl-3d0") == 0 ||
        strcmp(sysfs_path, "/sys/class/kgsl/kgsl-3d0/") == 0 ||
        strcmp(sysfs_path, "/proc/bus/input/devices") == 0) {
        pthread_mutex_unlock(&g_sim_mtx);
        errno = EACCES;
        return -1;
    }
    if (strncmp(sysfs_path, "/sys/class/kgsl/kgsl-3d0/devfreq", 32) == 0) {
        pthread_mutex_unlock(&g_sim_mtx);
        errno = ENOENT;
        return -1;
    }

    int rc = 0;
    if (strcmp(sysfs_path, "/sys/devices/system/cpu/online") == 0) {
        snprintf(out_buf, cap, "0-7\n");
    } else if (strncmp(sysfs_path, "/sys/devices/system/cpu/cpu", 27) == 0) {
        int cpu_id = sysfs_path[27] - '0';
        if (cpu_id < 0 || cpu_id > 7) {
            rc = -1;
        } else if (strstr(sysfs_path, "/topology/cluster_cpus") != NULL) {
            snprintf(out_buf, cap, "%s\n", (cpu_id >= 6) ? "c0" : "3f");
        } else if (strstr(sysfs_path, "/cache/index2/shared_cpu_list") != NULL) {
            snprintf(out_buf, cap, "%s\n", (cpu_id >= 6) ? "6-7" : "0-5");
        } else if (strstr(sysfs_path, "/cpufreq/scaling_available_frequencies") != NULL) {
            if (cpu_id >= 6) {
                snprintf(out_buf, cap,
                         "768000 883200 1017600 1132800 1267200 1382400 1497600 1632000 "
                         "1747200 1862400 1977600 2112000 2227200 2438400 2668800 2880000 "
                         "3129600 3398400 3648000 3763200 3859200 3974400 4070400 4185600 "
                         "4262400 4339200 4396800\n");
            } else {
                snprintf(out_buf, cap,
                         "384000 537600 691200 787200 883200 998400 1113600 1228800 "
                         "1324800 1440000 1555200 1670400 1785600 1900800 1996800 2112000 "
                         "2227200 2361600 2496000 2611200 2745600 2899200 3033600 3187200 "
                         "3302400 3398400 3513600 3628800\n");
            }
        } else if (strstr(sysfs_path, "/cpufreq/cpuinfo_max_freq") != NULL ||
                   strstr(sysfs_path, "/cpufreq/scaling_max_freq") != NULL) {
            snprintf(out_buf, cap, "%u\n",
                     (cpu_id >= 6) ? g_topo.prime_max_khz : g_topo.perf_max_khz);
        } else {
            rc = -1;
        }
    } else if (strcmp(sysfs_path, "/dev/cpuset/top-app/cpus") == 0 ||
               strcmp(sysfs_path, "/dev/cpuset/foreground/cpus") == 0 ||
               strcmp(sysfs_path, "/dev/cpuset/foreground_window/cpus") == 0) {
        snprintf(out_buf, cap, "0-7\n");
    } else if (strcmp(sysfs_path, "/dev/cpuset/background/cpus") == 0 ||
               strcmp(sysfs_path, "/dev/cpuset/system-background/cpus") == 0) {
        snprintf(out_buf, cap, "0-5\n");
    } else if (strcmp(sysfs_path, "/dev/cpuset/audio-app/cpus") == 0) {
        snprintf(out_buf, cap, "0-1\n");
    } else if (strcmp(sysfs_path, "/proc/meminfo") == 0) {
        snprintf(out_buf, cap,
                 "MemTotal:       11508664 kB\n"
                 "MemAvailable:    6063020 kB\n");
    } else if (strncmp(sysfs_path, "/sys/class/thermal/thermal_zone", 31) == 0) {
        int zone = -1;
        if (sscanf(sysfs_path + 31, "%d/temp", &zone) == 1) {
            if (zone == 67) {
                snprintf(out_buf, cap, "%u\n", g_topo.battery_temp_mc);
            } else if (zone == 60) {
                snprintf(out_buf, cap, "%u\n", g_topo.skin_front_mc);
            } else if (zone == 61) {
                snprintf(out_buf, cap, "%u\n", g_topo.skin_back_mc);
            } else if (zone == 65) {
                snprintf(out_buf, cap, "%u\n", g_topo.skin_user_mc);
            } else if (zone == 81) {
                snprintf(out_buf, cap, "28875\n");
            } else if (zone >= 24 && zone <= 27) {
                snprintf(out_buf, cap, "30100\n"); /* Prime CPU cluster thermal zones */
            } else if (zone >= 36 && zone <= 46) {
                snprintf(out_buf, cap, "29400\n"); /* Adreno 840 GPU thermal zones */
            } else if (zone == 59) {
                snprintf(out_buf, cap, "40\n");    /* socd: dimensionless trap */
            } else if (zone == 74) {
                snprintf(out_buf, cap, "3994\n");  /* vbat: mV trap */
            } else if (zone == 76) {
                snprintf(out_buf, cap, "477\n");   /* ibat: mA trap */
            } else if (zone == 62 || zone == 68 || zone == 71 ||
                       zone == 80 || zone == 82 || zone == 84) {
                snprintf(out_buf, cap, "0\n");     /* bcl level trap */
            } else if (zone == 56 || zone == 58) {
                snprintf(out_buf, cap, "105000\n");/* cpu-hw-trip threshold trap */
            } else if (zone == 98) {
                snprintf(out_buf, cap, "64767\n"); /* pmih010x_lite_tz outlier trap */
            } else {
                rc = -1;
            }
        } else {
            rc = -1;
        }
    } else if (strcmp(sysfs_path, "/sys/class/power_supply/battery/voltage_now") == 0) {
        snprintf(out_buf, cap, "3995000\n");
    } else if (strcmp(sysfs_path, "/sys/class/power_supply/battery/current_now") == 0) {
        if (g_bypass_charging) {
            snprintf(out_buf, cap, "0\n");
        } else {
            uint64_t ua = (g_topo.power_uw * 1000000ULL) / 3995000ULL;
            snprintf(out_buf, cap, "%llu\n", (unsigned long long)ua);
        }
    } else if (strcmp(sysfs_path, "/sys/class/power_supply/battery/power_now") == 0) {
        snprintf(out_buf, cap, "%llu\n",
                 g_bypass_charging ? 0ULL : (unsigned long long)g_topo.power_uw);
    } else if (strcmp(sysfs_path, "/sys/class/power_supply/battery/temp") == 0) {
        snprintf(out_buf, cap, "%u\n", g_topo.battery_temp_mc / 100u);
    } else if (strcmp(sysfs_path, "/sys/class/power_supply/battery/status") == 0) {
        snprintf(out_buf, cap, "%s\n", g_bypass_charging ? "Not charging" : "Discharging");
    } else if (strcmp(sysfs_path, "/sys/class/kgsl/kgsl-3d0/gpu_model") == 0) {
        snprintf(out_buf, cap, "Adreno840v2\n");
    } else if (strcmp(sysfs_path, "/sys/class/kgsl/kgsl-3d0/gpubusy") == 0) {
        snprintf(out_buf, cap, "412000 1000000\n");
    } else {
        rc = -1;
    }

    pthread_mutex_unlock(&g_sim_mtx);
    return rc;
}

void dw8_y700_sim_apply_thread_fp_env(void) {
    if (!dw8_y700_sim_is_enabled()) return;
    if (env_truthy(getenv("DW8_Y700_SIM_NO_FTZ"))) return;
#if defined(__x86_64__) || defined(__i386__)
    unsigned int mxcsr = __builtin_ia32_stmxcsr();
    mxcsr |= 0x8040u; /* FTZ (bit 15) | DAZ (bit 6) matching Adreno 840 shaderDenormFlushToZeroFloat32 */
    __builtin_ia32_ldmxcsr(mxcsr);
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= (1ULL << 24); /* FPCR.FZ */
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
#endif
}

int dw8_y700_sim_is_ftz_enabled(void) {
#if defined(__x86_64__) || defined(__i386__)
    unsigned int mxcsr = __builtin_ia32_stmxcsr();
    return ((mxcsr & 0x8040u) == 0x8040u) ? 1 : 0;
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return ((fpcr & (1ULL << 24)) != 0ULL) ? 1 : 0;
#else
    return 0;
#endif
}

int dw8_y700_sim_check_rss_budget(double rss_mb) {
    double max_mb = DW8_Y700_MAX_HOST_RSS_MB;
    const char *env_max = getenv("DW8_Y700_SIM_MAX_RSS_MB");
    if (env_max && env_max[0]) {
        double v = strtod(env_max, NULL);
        if (v > 0.0) max_mb = v;
    }
    pthread_mutex_lock(&g_sim_mtx);
    ensure_init_locked();
    if (rss_mb > max_mb) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "Host RSS %.1f MB exceeds Y700 12GB LMKD safety ceiling %.1f MB",
                 rss_mb, max_mb);
        record_violation_locked(msg);
        pthread_mutex_unlock(&g_sim_mtx);
        return -1;
    }
    pthread_mutex_unlock(&g_sim_mtx);
    return 0;
}

size_t dw8_y700_sim_get_worker_stack_size(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    return 0u;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    return 0u;
#endif
#endif
    if (!dw8_y700_sim_is_enabled()) return 0u;
    if (env_truthy(getenv("DW8_Y700_SIM_DEFAULT_STACK"))) return 0u;
    return DW8_Y700_BIONIC_WORKER_STACK_BYTES;
}

static int fault_flag_active(const char *flag) {
    const char *fi = getenv("DW8_Y700_SIM_FAULT_INJECT");
    if (fi && strstr(fi, flag) != NULL) return 1;
    return env_truthy(getenv("DW8_Y700_SIM"));
}

int dw8_y700_sim_fault_io_uring(void) {
    if (fault_flag_active("io_uring")) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

int dw8_y700_sim_check_guest_addr(uint64_t addr, uint64_t size) {
    (void)fault_flag_active("addr_2gb");
    if (addr >= 0x80000000ULL || size > 0x80000000ULL || addr + size > 0x80000000ULL) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

int dw8_y700_sim_run_lifecycle_stress(dw8_y700_lifecycle_cb_t cb, void *user_data,
                                      uint32_t cycles, double *out_max_recovery_ms) {
    if (!cb || cycles == 0u) return -1;
    if (cb(DW8_SIM_LC_CREATE, user_data) != 0) return -1;
    if (cb(DW8_SIM_LC_START, user_data) != 0) return -1;
    if (cb(DW8_SIM_LC_RESUME, user_data) != 0) return -1;
    if (cb(DW8_SIM_LC_SURFACE_CREATED, user_data) != 0) return -1;

    double max_ms = 0.0;
    for (uint32_t i = 0; i < cycles; ++i) {
        if (cb(DW8_SIM_LC_PAUSE, user_data) != 0) return -1;
        if (cb(DW8_SIM_LC_SURFACE_DESTROYED, user_data) != 0) return -1;
        if (cb(DW8_SIM_LC_DEVICE_LOST, user_data) != 0) return -1;

        double t0 = now_ms();
        if (cb(DW8_SIM_LC_HOT_RECOVER, user_data) != 0) return -1;
        if (cb(DW8_SIM_LC_SURFACE_CREATED, user_data) != 0) return -1;
        if (cb(DW8_SIM_LC_RESUME, user_data) != 0) return -1;
        double dt = now_ms() - t0;
        if (dt > max_ms) max_ms = dt;
    }

    if (cb(DW8_SIM_LC_PAUSE, user_data) != 0) return -1;
    if (cb(DW8_SIM_LC_SURFACE_DESTROYED, user_data) != 0) return -1;
    if (cb(DW8_SIM_LC_DESTROY, user_data) != 0) return -1;

    if (out_max_recovery_ms) *out_max_recovery_ms = max_ms;
    return (max_ms < 20.0) ? 0 : -1;
}
