#include "vk_adreno_internal.h"
#include "vk_pso_prewarm.h"
#include "vk_vvl_loader.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <pthread.h>

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window.h>
#endif

typedef enum dw8_atomic_policy {
    DW8_ATOMIC_CRITICAL_DATA = 0,
    DW8_ATOMIC_REGENERABLE_CACHE = 1
} dw8_atomic_policy_t;

typedef struct dw8_window_lease {
    void    *win;
    uint32_t generation;
    int      valid;
} dw8_window_lease_t;

extern "C" {
__attribute__((weak)) void *dw8_android_get_vk_instance_proc_addr(void);
__attribute__((weak)) void *dw8_android_get_native_window(void);
__attribute__((weak)) void  dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h);
__attribute__((weak)) int   dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease);
__attribute__((weak)) void  dw8_android_release_window_after_present(dw8_window_lease_t *lease);
__attribute__((weak)) int   dw8_android_is_surface_gen_stale(uint32_t gen);
__attribute__((weak)) uint32_t dw8_android_get_active_bound_gen(void);
__attribute__((weak)) int   dw8_sched_register_render_thread(void);
__attribute__((weak)) void  dw8_sched_pin_render_thread(void);
__attribute__((weak)) int   dw8_sched_register_vk_enc_thread(void);
__attribute__((weak)) void  dw8_sched_pin_vk_enc_thread(void);
__attribute__((weak)) int   dw8_atomic_write_file(const char *target_path, const void *buf, size_t len, dw8_atomic_policy_t policy);
__attribute__((weak)) int   dw8_validate_magic_u32(const void *buf, size_t len, void *expected_magic_u32_ptr);
__attribute__((weak)) void  dw8_watchdog_heartbeat(int thread_slot);
__attribute__((weak)) void  dw8_watchdog_set_exempt(uint32_t mask, int enable);
__attribute__((weak)) void  dw8_crash_record_gfx_op(uint32_t op_tag, uint32_t arg0, uint32_t arg1);
__attribute__((weak)) void  dw8_crash_register_vk_breadcrumbs(const void *gpu_slots, uint32_t slot_count, const void *cpu_draw_ring, uint32_t draw_ring_cap);
void dw8_vk_reset_stream_source_freq(void);
}

namespace fs = std::filesystem;

namespace dw8::vk {

namespace {

AdrenoBackend g_backend;

const char *const kForbiddenExts[9] = {
    "VK_EXT_shader_object",
    "VK_KHR_swapchain_maintenance1",
    "VK_EXT_present_timing",
    "VK_KHR_present_wait",
    "VK_KHR_present_wait2",
    "VK_EXT_extended_dynamic_state3",
    "VK_KHR_maintenance8",
    "VK_EXT_attachment_feedback_loop_layout",
    "VK_KHR_unified_image_layouts",
};

const char *const kAllowedY700Exts[183] = {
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
    "VK_QCOM_ycbcr_degamma",
};

std::atomic<uint64_t> g_vk_clear_ops{0};
std::atomic<uint64_t> g_vk_multi_rect_clears{0};
uint32_t g_last_logged_out_w = 0u;
uint32_t g_last_logged_out_h = 0u;
char g_last_logged_out_mode[48] = {0};

int env_truthy(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0] || std::strcmp(v, "0") == 0) return 0;
    return 1;
}

uint32_t env_u32(const char *name, uint32_t def) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return def;
    long val = std::strtol(v, nullptr, 0);
    return val > 0 ? static_cast<uint32_t>(val) : def;
}

void resolve_guarded_vk_out_dims(uint32_t &out_w, uint32_t &out_h) {
    uint32_t req_w = env_u32("DW8_VK_OUT_W", DW8_VK_NATIVE_WIDTH);
    uint32_t req_h = env_u32("DW8_VK_OUT_H", DW8_VK_NATIVE_HEIGHT);
    const bool eff_val = (env_truthy("DW8_VK_VALIDATION") != 0);
    const bool eff_oracle = (env_truthy("DW8_DXVK_ORACLE_1200P") != 0);
    const bool eff_custom = (env_truthy("DW8_VK_ALLOW_CUSTOM_RES") != 0);
    const bool perf_sampling_forced = (env_truthy("DW8_VK_PERF_SAMPLING") != 0);
    const char *mode_str = "native_3040x1904";

    if (req_w != DW8_VK_NATIVE_WIDTH || req_h != DW8_VK_NATIVE_HEIGHT) {
        const bool allow_oracle_1200p =
            !perf_sampling_forced && eff_oracle && (req_w == 1920u && req_h == 1200u);
        const bool allow_vvl_fast_960x600 =
            !perf_sampling_forced && eff_val && (req_w == 960u && req_h == 600u);

        if (allow_vvl_fast_960x600) {
            mode_str = "vvl_fast_replay_960x600";
        } else if (allow_oracle_1200p) {
            mode_str = "dxvk_oracle_1200p";
        } else if (eff_custom) {
            mode_str = "custom_res";
        } else {
            std::fprintf(stderr,
                         "[vk_adreno] Guard rejected non-3040x1904 DW8_VK_OUT_W/H=%ux%u "
                         "(validation=%d oracle_1200p=%d custom=%d perf_sampling=%d); "
                         "clamping to 3040x1904\n",
                         req_w, req_h,
                         eff_val ? 1 : 0, eff_oracle ? 1 : 0, eff_custom ? 1 : 0,
                         perf_sampling_forced ? 1 : 0);
            req_w = DW8_VK_NATIVE_WIDTH;
            req_h = DW8_VK_NATIVE_HEIGHT;
            mode_str = "clamped_3040x1904";
        }
    }

    if (g_last_logged_out_w != req_w ||
        g_last_logged_out_h != req_h ||
        std::strcmp(g_last_logged_out_mode, mode_str) != 0) {
        g_last_logged_out_w = req_w;
        g_last_logged_out_h = req_h;
        std::snprintf(g_last_logged_out_mode, sizeof(g_last_logged_out_mode), "%s", mode_str);
        std::fprintf(stderr,
                     "[vk_adreno] Output dims resolved: out=%ux%u mode=%s (validation=%d oracle_1200p=%d)\n",
                     req_w, req_h, mode_str,
                     eff_val ? 1 : 0, eff_oracle ? 1 : 0);
    }

    out_w = req_w;
    out_h = req_h;
}

VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT *data,
    void * /*user_data*/) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        g_backend.vuid_errors.fetch_add(1, std::memory_order_relaxed);
        if (data && data->pMessage) {
            std::fprintf(stderr, "[vk_adreno][VUID ERROR] %s: %s\n",
                         data->pMessageIdName ? data->pMessageIdName : "?",
                         data->pMessage);
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_ERROR, "DW8Vk", "[VUID ERROR] %s: %s",
                                data->pMessageIdName ? data->pMessageIdName : "?",
                                data->pMessage);
#endif
        }
    }
    return VK_FALSE;
}

template <typename Pfn>
Pfn load_inst_fn(VkDispatch &vk, VkInstance inst, const char *name) {
    return reinterpret_cast<Pfn>(vk.pfn_vkGetInstanceProcAddr(inst, name));
}

template <typename Pfn>
Pfn load_dev_fn(VkDispatch &vk, VkDevice dev, const char *name) {
    return reinterpret_cast<Pfn>(vk.pfn_vkGetDeviceProcAddr(dev, name));
}

bool load_vulkan_loader(VkDispatch &vk) {
    if (vk.pfn_vkGetInstanceProcAddr) {
        PFN_vkGetInstanceProcAddr wrapped = wrap_gipa_with_bundled_vvl(vk.pfn_vkGetInstanceProcAddr);
        if (wrapped != vk.pfn_vkGetInstanceProcAddr) {
            vk.pfn_vkGetInstanceProcAddr = wrapped;
            vk.pfn_vkCreateInstance =
                load_inst_fn<PFN_vkCreateInstance>(vk, VK_NULL_HANDLE, "vkCreateInstance");
            vk.pfn_vkEnumerateInstanceExtensionProperties =
                load_inst_fn<PFN_vkEnumerateInstanceExtensionProperties>(
                    vk, VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
            vk.pfn_vkEnumerateInstanceLayerProperties =
                load_inst_fn<PFN_vkEnumerateInstanceLayerProperties>(
                    vk, VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties");
        }
        return vk.pfn_vkCreateInstance != nullptr;
    }

#ifdef __ANDROID__
    if (dw8_android_get_vk_instance_proc_addr) {
        void *p = dw8_android_get_vk_instance_proc_addr();
        if (p) {
            vk.pfn_vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(p);
        }
    }
    if (!vk.pfn_vkGetInstanceProcAddr) {
        const char *paths[] = {
            "libvulkan.so",
            "/system/lib64/libvulkan.so",
        };
        for (const char *p : paths) {
            vk.lib_handle = dlopen(p, RTLD_NOLOAD | RTLD_LAZY);
            if (!vk.lib_handle) vk.lib_handle = dlopen(p, RTLD_NOW | RTLD_LOCAL);
            if (vk.lib_handle) break;
        }
    }
#else
    const char *paths[] = {
        "libvulkan.so.1",
        "libvulkan.so",
    };
    for (const char *p : paths) {
        vk.lib_handle = dlopen(p, RTLD_NOW | RTLD_LOCAL);
        if (vk.lib_handle) break;
    }
#endif

    if (!vk.pfn_vkGetInstanceProcAddr && vk.lib_handle) {
        vk.pfn_vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(vk.lib_handle, "vkGetInstanceProcAddr"));
    }
    if (!vk.pfn_vkGetInstanceProcAddr) return false;
    vk.pfn_vkGetInstanceProcAddr = wrap_gipa_with_bundled_vvl(vk.pfn_vkGetInstanceProcAddr);

    vk.pfn_vkCreateInstance =
        load_inst_fn<PFN_vkCreateInstance>(vk, VK_NULL_HANDLE, "vkCreateInstance");
    vk.pfn_vkEnumerateInstanceExtensionProperties =
        load_inst_fn<PFN_vkEnumerateInstanceExtensionProperties>(
            vk, VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    vk.pfn_vkEnumerateInstanceLayerProperties =
        load_inst_fn<PFN_vkEnumerateInstanceLayerProperties>(
            vk, VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties");

    return vk.pfn_vkCreateInstance != nullptr;
}

void resolve_instance_procs(VkDispatch &vk, VkInstance inst) {
    vk.pfn_vkDestroyInstance = load_inst_fn<PFN_vkDestroyInstance>(vk, inst, "vkDestroyInstance");
    vk.pfn_vkGetDeviceProcAddr = load_inst_fn<PFN_vkGetDeviceProcAddr>(vk, inst, "vkGetDeviceProcAddr");
    vk.pfn_vkEnumeratePhysicalDevices = load_inst_fn<PFN_vkEnumeratePhysicalDevices>(vk, inst, "vkEnumeratePhysicalDevices");
    vk.pfn_vkGetPhysicalDeviceProperties = load_inst_fn<PFN_vkGetPhysicalDeviceProperties>(vk, inst, "vkGetPhysicalDeviceProperties");
    vk.pfn_vkGetPhysicalDeviceProperties2 = load_inst_fn<PFN_vkGetPhysicalDeviceProperties2>(vk, inst, "vkGetPhysicalDeviceProperties2");
    vk.pfn_vkGetPhysicalDeviceFeatures2 = load_inst_fn<PFN_vkGetPhysicalDeviceFeatures2>(vk, inst, "vkGetPhysicalDeviceFeatures2");
    vk.pfn_vkGetPhysicalDeviceMemoryProperties = load_inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(vk, inst, "vkGetPhysicalDeviceMemoryProperties");
    vk.pfn_vkGetPhysicalDeviceQueueFamilyProperties = load_inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(vk, inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    vk.pfn_vkEnumerateDeviceExtensionProperties = load_inst_fn<PFN_vkEnumerateDeviceExtensionProperties>(vk, inst, "vkEnumerateDeviceExtensionProperties");
    vk.pfn_vkGetPhysicalDeviceFormatProperties = load_inst_fn<PFN_vkGetPhysicalDeviceFormatProperties>(vk, inst, "vkGetPhysicalDeviceFormatProperties");
    vk.pfn_vkCreateDevice = load_inst_fn<PFN_vkCreateDevice>(vk, inst, "vkCreateDevice");
    vk.pfn_vkDestroySurfaceKHR = load_inst_fn<PFN_vkDestroySurfaceKHR>(vk, inst, "vkDestroySurfaceKHR");
    vk.pfn_vkGetPhysicalDeviceSurfaceSupportKHR = load_inst_fn<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(vk, inst, "vkGetPhysicalDeviceSurfaceSupportKHR");
    vk.pfn_vkGetPhysicalDeviceSurfaceCapabilitiesKHR = load_inst_fn<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(vk, inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    vk.pfn_vkGetPhysicalDeviceSurfaceFormatsKHR = load_inst_fn<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(vk, inst, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    vk.pfn_vkGetPhysicalDeviceSurfacePresentModesKHR = load_inst_fn<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(vk, inst, "vkGetPhysicalDeviceSurfacePresentModesKHR");
#ifdef __ANDROID__
    vk.pfn_vkCreateAndroidSurfaceKHR = load_inst_fn<PFN_vkCreateAndroidSurfaceKHR>(vk, inst, "vkCreateAndroidSurfaceKHR");
#endif
    vk.pfn_vkCreateDebugUtilsMessengerEXT = load_inst_fn<PFN_vkCreateDebugUtilsMessengerEXT>(vk, inst, "vkCreateDebugUtilsMessengerEXT");
    vk.pfn_vkDestroyDebugUtilsMessengerEXT = load_inst_fn<PFN_vkDestroyDebugUtilsMessengerEXT>(vk, inst, "vkDestroyDebugUtilsMessengerEXT");
}

void resolve_device_procs(VkDispatch &vk, VkDevice dev) {
    vk.pfn_vkDestroyDevice = load_dev_fn<PFN_vkDestroyDevice>(vk, dev, "vkDestroyDevice");
    vk.pfn_vkDeviceWaitIdle = load_dev_fn<PFN_vkDeviceWaitIdle>(vk, dev, "vkDeviceWaitIdle");
    vk.pfn_vkGetDeviceQueue = load_dev_fn<PFN_vkGetDeviceQueue>(vk, dev, "vkGetDeviceQueue");
    vk.pfn_vkQueueSubmit2 = load_dev_fn<PFN_vkQueueSubmit2>(vk, dev, "vkQueueSubmit2");
    if (!vk.pfn_vkQueueSubmit2) vk.pfn_vkQueueSubmit2 = load_dev_fn<PFN_vkQueueSubmit2>(vk, dev, "vkQueueSubmit2KHR");
    vk.pfn_vkQueueWaitIdle = load_dev_fn<PFN_vkQueueWaitIdle>(vk, dev, "vkQueueWaitIdle");
    vk.pfn_vkCreateCommandPool = load_dev_fn<PFN_vkCreateCommandPool>(vk, dev, "vkCreateCommandPool");
    vk.pfn_vkDestroyCommandPool = load_dev_fn<PFN_vkDestroyCommandPool>(vk, dev, "vkDestroyCommandPool");
    vk.pfn_vkResetCommandPool = load_dev_fn<PFN_vkResetCommandPool>(vk, dev, "vkResetCommandPool");
    vk.pfn_vkAllocateCommandBuffers = load_dev_fn<PFN_vkAllocateCommandBuffers>(vk, dev, "vkAllocateCommandBuffers");
    vk.pfn_vkFreeCommandBuffers = load_dev_fn<PFN_vkFreeCommandBuffers>(vk, dev, "vkFreeCommandBuffers");
    vk.pfn_vkBeginCommandBuffer = load_dev_fn<PFN_vkBeginCommandBuffer>(vk, dev, "vkBeginCommandBuffer");
    vk.pfn_vkEndCommandBuffer = load_dev_fn<PFN_vkEndCommandBuffer>(vk, dev, "vkEndCommandBuffer");
    vk.pfn_vkResetCommandBuffer = load_dev_fn<PFN_vkResetCommandBuffer>(vk, dev, "vkResetCommandBuffer");
    vk.pfn_vkCreateFence = load_dev_fn<PFN_vkCreateFence>(vk, dev, "vkCreateFence");
    vk.pfn_vkDestroyFence = load_dev_fn<PFN_vkDestroyFence>(vk, dev, "vkDestroyFence");
    vk.pfn_vkWaitForFences = load_dev_fn<PFN_vkWaitForFences>(vk, dev, "vkWaitForFences");
    vk.pfn_vkResetFences = load_dev_fn<PFN_vkResetFences>(vk, dev, "vkResetFences");
    vk.pfn_vkCreateSemaphore = load_dev_fn<PFN_vkCreateSemaphore>(vk, dev, "vkCreateSemaphore");
    vk.pfn_vkDestroySemaphore = load_dev_fn<PFN_vkDestroySemaphore>(vk, dev, "vkDestroySemaphore");
    vk.pfn_vkWaitSemaphores = load_dev_fn<PFN_vkWaitSemaphores>(vk, dev, "vkWaitSemaphores");
    if (!vk.pfn_vkWaitSemaphores) vk.pfn_vkWaitSemaphores = load_dev_fn<PFN_vkWaitSemaphores>(vk, dev, "vkWaitSemaphoresKHR");
    vk.pfn_vkGetSemaphoreCounterValue = load_dev_fn<PFN_vkGetSemaphoreCounterValue>(vk, dev, "vkGetSemaphoreCounterValue");
    vk.pfn_vkAllocateMemory = load_dev_fn<PFN_vkAllocateMemory>(vk, dev, "vkAllocateMemory");
    vk.pfn_vkFreeMemory = load_dev_fn<PFN_vkFreeMemory>(vk, dev, "vkFreeMemory");
    vk.pfn_vkMapMemory = load_dev_fn<PFN_vkMapMemory>(vk, dev, "vkMapMemory");
    vk.pfn_vkUnmapMemory = load_dev_fn<PFN_vkUnmapMemory>(vk, dev, "vkUnmapMemory");
    vk.pfn_vkFlushMappedMemoryRanges = load_dev_fn<PFN_vkFlushMappedMemoryRanges>(vk, dev, "vkFlushMappedMemoryRanges");
    vk.pfn_vkCreateBuffer = load_dev_fn<PFN_vkCreateBuffer>(vk, dev, "vkCreateBuffer");
    vk.pfn_vkDestroyBuffer = load_dev_fn<PFN_vkDestroyBuffer>(vk, dev, "vkDestroyBuffer");
    vk.pfn_vkGetBufferMemoryRequirements = load_dev_fn<PFN_vkGetBufferMemoryRequirements>(vk, dev, "vkGetBufferMemoryRequirements");
    vk.pfn_vkBindBufferMemory = load_dev_fn<PFN_vkBindBufferMemory>(vk, dev, "vkBindBufferMemory");
    vk.pfn_vkCreateImage = load_dev_fn<PFN_vkCreateImage>(vk, dev, "vkCreateImage");
    vk.pfn_vkDestroyImage = load_dev_fn<PFN_vkDestroyImage>(vk, dev, "vkDestroyImage");
    vk.pfn_vkGetImageMemoryRequirements = load_dev_fn<PFN_vkGetImageMemoryRequirements>(vk, dev, "vkGetImageMemoryRequirements");
    vk.pfn_vkGetImageMemoryRequirements2 = load_dev_fn<PFN_vkGetImageMemoryRequirements2>(vk, dev, "vkGetImageMemoryRequirements2");
    if (!vk.pfn_vkGetImageMemoryRequirements2) {
        vk.pfn_vkGetImageMemoryRequirements2 = load_dev_fn<PFN_vkGetImageMemoryRequirements2>(vk, dev, "vkGetImageMemoryRequirements2KHR");
    }
    vk.pfn_vkBindImageMemory = load_dev_fn<PFN_vkBindImageMemory>(vk, dev, "vkBindImageMemory");
    vk.pfn_vkCreateImageView = load_dev_fn<PFN_vkCreateImageView>(vk, dev, "vkCreateImageView");
    vk.pfn_vkDestroyImageView = load_dev_fn<PFN_vkDestroyImageView>(vk, dev, "vkDestroyImageView");
    vk.pfn_vkCreateSampler = load_dev_fn<PFN_vkCreateSampler>(vk, dev, "vkCreateSampler");
    vk.pfn_vkDestroySampler = load_dev_fn<PFN_vkDestroySampler>(vk, dev, "vkDestroySampler");
    vk.pfn_vkCreateShaderModule = load_dev_fn<PFN_vkCreateShaderModule>(vk, dev, "vkCreateShaderModule");
    vk.pfn_vkDestroyShaderModule = load_dev_fn<PFN_vkDestroyShaderModule>(vk, dev, "vkDestroyShaderModule");
    vk.pfn_vkCreatePipelineCache = load_dev_fn<PFN_vkCreatePipelineCache>(vk, dev, "vkCreatePipelineCache");
    vk.pfn_vkDestroyPipelineCache = load_dev_fn<PFN_vkDestroyPipelineCache>(vk, dev, "vkDestroyPipelineCache");
    vk.pfn_vkGetPipelineCacheData = load_dev_fn<PFN_vkGetPipelineCacheData>(vk, dev, "vkGetPipelineCacheData");
    vk.pfn_vkMergePipelineCaches = load_dev_fn<PFN_vkMergePipelineCaches>(vk, dev, "vkMergePipelineCaches");
    vk.pfn_vkCreateDescriptorSetLayout = load_dev_fn<PFN_vkCreateDescriptorSetLayout>(vk, dev, "vkCreateDescriptorSetLayout");
    vk.pfn_vkDestroyDescriptorSetLayout = load_dev_fn<PFN_vkDestroyDescriptorSetLayout>(vk, dev, "vkDestroyDescriptorSetLayout");
    vk.pfn_vkCreatePipelineLayout = load_dev_fn<PFN_vkCreatePipelineLayout>(vk, dev, "vkCreatePipelineLayout");
    vk.pfn_vkDestroyPipelineLayout = load_dev_fn<PFN_vkDestroyPipelineLayout>(vk, dev, "vkDestroyPipelineLayout");
    vk.pfn_vkCreateGraphicsPipelines = load_dev_fn<PFN_vkCreateGraphicsPipelines>(vk, dev, "vkCreateGraphicsPipelines");
    vk.pfn_vkDestroyPipeline = load_dev_fn<PFN_vkDestroyPipeline>(vk, dev, "vkDestroyPipeline");
    vk.pfn_vkCreateDescriptorPool = load_dev_fn<PFN_vkCreateDescriptorPool>(vk, dev, "vkCreateDescriptorPool");
    vk.pfn_vkDestroyDescriptorPool = load_dev_fn<PFN_vkDestroyDescriptorPool>(vk, dev, "vkDestroyDescriptorPool");
    vk.pfn_vkResetDescriptorPool = load_dev_fn<PFN_vkResetDescriptorPool>(vk, dev, "vkResetDescriptorPool");
    vk.pfn_vkAllocateDescriptorSets = load_dev_fn<PFN_vkAllocateDescriptorSets>(vk, dev, "vkAllocateDescriptorSets");
    vk.pfn_vkUpdateDescriptorSets = load_dev_fn<PFN_vkUpdateDescriptorSets>(vk, dev, "vkUpdateDescriptorSets");
    vk.pfn_vkCreateSwapchainKHR = load_dev_fn<PFN_vkCreateSwapchainKHR>(vk, dev, "vkCreateSwapchainKHR");
    vk.pfn_vkDestroySwapchainKHR = load_dev_fn<PFN_vkDestroySwapchainKHR>(vk, dev, "vkDestroySwapchainKHR");
    vk.pfn_vkGetSwapchainImagesKHR = load_dev_fn<PFN_vkGetSwapchainImagesKHR>(vk, dev, "vkGetSwapchainImagesKHR");
    vk.pfn_vkAcquireNextImageKHR = load_dev_fn<PFN_vkAcquireNextImageKHR>(vk, dev, "vkAcquireNextImageKHR");
    vk.pfn_vkQueuePresentKHR = load_dev_fn<PFN_vkQueuePresentKHR>(vk, dev, "vkQueuePresentKHR");
    vk.pfn_vkGetRefreshCycleDurationGOOGLE = load_dev_fn<PFN_vkGetRefreshCycleDurationGOOGLE>(vk, dev, "vkGetRefreshCycleDurationGOOGLE");
    vk.pfn_vkGetPastPresentationTimingGOOGLE = load_dev_fn<PFN_vkGetPastPresentationTimingGOOGLE>(vk, dev, "vkGetPastPresentationTimingGOOGLE");
    vk.pfn_vkCmdBeginRendering = load_dev_fn<PFN_vkCmdBeginRendering>(vk, dev, "vkCmdBeginRendering");
    if (!vk.pfn_vkCmdBeginRendering) vk.pfn_vkCmdBeginRendering = load_dev_fn<PFN_vkCmdBeginRendering>(vk, dev, "vkCmdBeginRenderingKHR");
    vk.pfn_vkCmdEndRendering = load_dev_fn<PFN_vkCmdEndRendering>(vk, dev, "vkCmdEndRendering");
    if (!vk.pfn_vkCmdEndRendering) vk.pfn_vkCmdEndRendering = load_dev_fn<PFN_vkCmdEndRendering>(vk, dev, "vkCmdEndRenderingKHR");
    vk.pfn_vkCmdPipelineBarrier2 = load_dev_fn<PFN_vkCmdPipelineBarrier2>(vk, dev, "vkCmdPipelineBarrier2");
    if (!vk.pfn_vkCmdPipelineBarrier2) vk.pfn_vkCmdPipelineBarrier2 = load_dev_fn<PFN_vkCmdPipelineBarrier2>(vk, dev, "vkCmdPipelineBarrier2KHR");
    vk.pfn_vkCmdBindPipeline = load_dev_fn<PFN_vkCmdBindPipeline>(vk, dev, "vkCmdBindPipeline");
    vk.pfn_vkCmdBindDescriptorSets = load_dev_fn<PFN_vkCmdBindDescriptorSets>(vk, dev, "vkCmdBindDescriptorSets");
    vk.pfn_vkCmdPushConstants = load_dev_fn<PFN_vkCmdPushConstants>(vk, dev, "vkCmdPushConstants");
    vk.pfn_vkCmdSetViewport = load_dev_fn<PFN_vkCmdSetViewport>(vk, dev, "vkCmdSetViewport");
    vk.pfn_vkCmdSetScissor = load_dev_fn<PFN_vkCmdSetScissor>(vk, dev, "vkCmdSetScissor");
    vk.pfn_vkCmdBindVertexBuffers = load_dev_fn<PFN_vkCmdBindVertexBuffers>(vk, dev, "vkCmdBindVertexBuffers");
    vk.pfn_vkCmdBindIndexBuffer = load_dev_fn<PFN_vkCmdBindIndexBuffer>(vk, dev, "vkCmdBindIndexBuffer");
    vk.pfn_vkCmdDraw = load_dev_fn<PFN_vkCmdDraw>(vk, dev, "vkCmdDraw");
    vk.pfn_vkCmdDrawIndexed = load_dev_fn<PFN_vkCmdDrawIndexed>(vk, dev, "vkCmdDrawIndexed");
    vk.pfn_vkCmdCopyBufferToImage = load_dev_fn<PFN_vkCmdCopyBufferToImage>(vk, dev, "vkCmdCopyBufferToImage");
    vk.pfn_vkCmdCopyImage = load_dev_fn<PFN_vkCmdCopyImage>(vk, dev, "vkCmdCopyImage");
    vk.pfn_vkCmdCopyImageToBuffer = load_dev_fn<PFN_vkCmdCopyImageToBuffer>(vk, dev, "vkCmdCopyImageToBuffer");
    vk.pfn_vkCmdCopyBuffer = load_dev_fn<PFN_vkCmdCopyBuffer>(vk, dev, "vkCmdCopyBuffer");
    vk.pfn_vkCmdBlitImage = load_dev_fn<PFN_vkCmdBlitImage>(vk, dev, "vkCmdBlitImage");
    vk.pfn_vkCmdClearAttachments = load_dev_fn<PFN_vkCmdClearAttachments>(vk, dev, "vkCmdClearAttachments");
    vk.pfn_vkCmdSetDepthBias = load_dev_fn<PFN_vkCmdSetDepthBias>(vk, dev, "vkCmdSetDepthBias");
    vk.pfn_vkCmdSetStencilReference = load_dev_fn<PFN_vkCmdSetStencilReference>(vk, dev, "vkCmdSetStencilReference");
    vk.pfn_vkCmdSetBlendConstants = load_dev_fn<PFN_vkCmdSetBlendConstants>(vk, dev, "vkCmdSetBlendConstants");
    vk.pfn_vkCmdSetStencilCompareMask = load_dev_fn<PFN_vkCmdSetStencilCompareMask>(vk, dev, "vkCmdSetStencilCompareMask");
    vk.pfn_vkCmdSetStencilWriteMask = load_dev_fn<PFN_vkCmdSetStencilWriteMask>(vk, dev, "vkCmdSetStencilWriteMask");
    vk.pfn_vkCmdFillBuffer = load_dev_fn<PFN_vkCmdFillBuffer>(vk, dev, "vkCmdFillBuffer");
    vk.pfn_vkCmdBindTileMemoryQCOM = load_dev_fn<PFN_vkCmdBindTileMemoryQCOM>(vk, dev, "vkCmdBindTileMemoryQCOM");
    vk.pfn_vkGetDeviceFaultInfoEXT = load_dev_fn<PFN_vkGetDeviceFaultInfoEXT>(vk, dev, "vkGetDeviceFaultInfoEXT");
}

void destroy_swapchain_only(AdrenoBackend &b) {
    for (VkSemaphore sem : b.swap_render_done) {
        if (sem != VK_NULL_HANDLE && b.vk.pfn_vkDestroySemaphore) {
            b.vk.pfn_vkDestroySemaphore(b.device, sem, nullptr);
        }
    }
    b.swap_render_done.clear();
    for (VkImageView iv : b.swap_views) {
        if (iv != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
            b.vk.pfn_vkDestroyImageView(b.device, iv, nullptr);
        }
    }
    b.swap_views.clear();
    b.swap_images.clear();
    if (b.swapchain != VK_NULL_HANDLE && b.vk.pfn_vkDestroySwapchainKHR) {
        b.vk.pfn_vkDestroySwapchainKHR(b.device, b.swapchain, nullptr);
        b.swapchain = VK_NULL_HANDLE;
    }
}

bool create_swapchain_only(AdrenoBackend &b) {
    if (b.surface == VK_NULL_HANDLE || !b.vk.pfn_vkCreateSwapchainKHR) {
        b.headless_offscreen = 1;
        return true;
    }
    VkSurfaceCapabilitiesKHR caps{};
    b.vk.pfn_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(b.phys, b.surface, &caps);

    /* Negotiate a driver-supported swapchain format (Android SurfaceFlinger typically
     * exposes R8G8B8A8_UNORM rather than B8G8R8A8_UNORM; vkCmdBlitImage handles swizzle). */
    VkColorSpaceKHR swap_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (b.vk.pfn_vkGetPhysicalDeviceSurfaceFormatsKHR) {
        uint32_t fmt_cnt = 0;
        if (b.vk.pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(b.phys, b.surface, &fmt_cnt, nullptr) == VK_SUCCESS &&
            fmt_cnt > 0) {
            std::vector<VkSurfaceFormatKHR> fmts(fmt_cnt);
            if (b.vk.pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(b.phys, b.surface, &fmt_cnt, fmts.data()) == VK_SUCCESS) {
                bool found = false;
                const VkFormat preferred[2] = {
#ifdef __ANDROID__
                    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM
#else
                    VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM
#endif
                };
                for (VkFormat want : preferred) {
                    for (const auto &sf : fmts) {
                        if (sf.format == want && sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                            b.swap_format = sf.format;
                            swap_color_space = sf.colorSpace;
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                }
                if (!found && fmts[0].format != VK_FORMAT_UNDEFINED) {
                    b.swap_format = fmts[0].format;
                    swap_color_space = fmts[0].colorSpace;
                }
            }
        }
    }

    /* P1-3: Always request IDENTITY preTransform when supported so SurfaceFlinger/DPU
     * performs 0-cost landscape rotation on portrait-native panels (Y700 Gen 5 TB323FU). */
    const VkSurfaceTransformFlagBitsKHR pre_transform =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : (caps.currentTransform ? caps.currentTransform : VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

    uint32_t w = b.out_width;
    uint32_t h = b.out_height;
    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0) {
        uint32_t cw = caps.currentExtent.width;
        uint32_t ch = caps.currentExtent.height;
        /* When using IDENTITY preTransform on a portrait-native panel whose currentTransform
         * is 90/270 deg, ensure landscape extent matches the landscape ANativeWindow. */
        if (pre_transform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
            (caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
                                      VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) != 0u &&
            b.out_width > b.out_height && cw < ch) {
            std::swap(cw, ch);
        }
        w = std::clamp(cw, caps.minImageExtent.width, caps.maxImageExtent.width);
        h = std::clamp(ch, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    uint32_t img_cnt = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount > 0 && img_cnt > caps.maxImageCount) img_cnt = caps.maxImageCount;

    VkImageUsageFlags want_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0u) {
        want_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }

    /* NEVER request VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT on swapchain */
    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = b.surface;
    sci.minImageCount = img_cnt;
    sci.imageFormat = b.swap_format;
    sci.imageColorSpace = swap_color_space;
    sci.imageExtent = {w, h};
    sci.imageArrayLayers = 1;
    sci.imageUsage = want_usage;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkCompositeAlphaFlagBitsKHR chosen_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0u) {
        chosen_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0u) {
        chosen_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0u) {
        chosen_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != 0u) {
        chosen_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
    }
    sci.preTransform = pre_transform;
    sci.compositeAlpha = chosen_alpha;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;

    VkResult sc_rc = b.vk.pfn_vkCreateSwapchainKHR(b.device, &sci, nullptr, &b.swapchain);
    if (sc_rc != VK_SUCCESS) {
        std::fprintf(stderr,
                     "[vk_adreno] vkCreateSwapchainKHR failed rc=%d extent=%ux%u fmt=%d preT=0x%x curT=0x%x\n",
                     static_cast<int>(sc_rc), w, h, static_cast<int>(b.swap_format),
                     static_cast<unsigned>(pre_transform), static_cast<unsigned>(caps.currentTransform));
        return false;
    }
    uint32_t cnt = 0;
    b.vk.pfn_vkGetSwapchainImagesKHR(b.device, b.swapchain, &cnt, nullptr);
    b.swap_images.resize(cnt);
    b.vk.pfn_vkGetSwapchainImagesKHR(b.device, b.swapchain, &cnt, b.swap_images.data());
    b.swap_views.resize(cnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < cnt; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = b.swap_images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = b.swap_format;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &b.swap_views[i]) != VK_SUCCESS) {
            return false;
        }
    }
    b.swap_render_done.resize(cnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < cnt; ++i) {
        VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (b.vk.pfn_vkCreateSemaphore(b.device, &smci, nullptr, &b.swap_render_done[i]) != VK_SUCCESS) {
            return false;
        }
    }
    b.out_width = w;
    b.out_height = h;
    b.telemetry.swapchain_image_count = cnt;
    b.headless_offscreen = 0;
    std::fprintf(stderr,
                 "[vk_adreno] Swapchain ready: %ux%u fmt=%d imgs=%u preT=0x%x curT=0x%x surface_gen=%llu\n",
                 w, h, static_cast<int>(b.swap_format), cnt,
                 static_cast<unsigned>(pre_transform), static_cast<unsigned>(caps.currentTransform),
                 static_cast<unsigned long long>(b.surface_gen));
    return true;
}

bool create_render_targets(AdrenoBackend &b) {
    destroy_texture_obj(b, b.scene_rt);
    destroy_texture_obj(b, b.scene_depth);
    destroy_texture_obj(b, b.composite_rt);
    destroy_texture_obj(b, b.gamma_out_rt);
    destroy_texture_obj(b, b.fdm_map);

    const uint32_t sw = b.scene_width;
    const uint32_t sh = b.scene_height;

    /* P0-1: Real VK_QCOM_tile_memory_heap requires vkCmdBindTileMemoryQCOM + in-pass resolve
     * (deferred to Phase E). Gate on DW8_VK_ENABLE_TILE_HEAP=1 on real hardware so scene_rt /
     * scene_depth allocate on normal DEVICE_LOCAL DRAM and survive cross-pass blits/sampling. */
    const bool use_qcom_tile_heap = (b.has_tile_memory_qcom && env_truthy("DW8_VK_ENABLE_TILE_HEAP"));

    /* 3D Scene RT: allocate in normal DEVICE_LOCAL DRAM by default (TILE_MEMORY_BIT_QCOM opt-in only).
     * Enable MUTABLE_FORMAT_BIT when not using tile heap so D3DRS_SRGBWRITEENABLE can use B8G8R8A8_SRGB. */
    VkImageUsageFlags rt_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                 VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (b.has_local_read) rt_usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if (use_qcom_tile_heap) rt_usage |= VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM;

    const VkImageCreateFlags scene_rt_flags =
        use_qcom_tile_heap ? 0u : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    b.scene_rt.is_rt = 1;
    b.scene_rt.selected_mem_type = allocate_image_with_tile_fallback(
        b.scene_rt, scene_rt_flags, rt_usage, sw, sh, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    if (b.scene_rt.image == VK_NULL_HANDLE) return false;
    b.telemetry.tile_heap_type_selected = b.scene_rt.selected_mem_type;

    /* Depth-stencil */
    VkImageUsageFlags ds_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                 VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!use_qcom_tile_heap) {
        ds_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    if (use_qcom_tile_heap) ds_usage |= VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM;
    b.scene_depth.is_depth = 1;
    allocate_image_with_tile_fallback(
        b.scene_depth, 0u, ds_usage, sw, sh, b.depth_vk_fmt,
        vk_depth_aspect_for_format(b.depth_vk_fmt));
    if (b.scene_depth.image == VK_NULL_HANDLE) return false;

    /* Native 3040x1904 composite / UI RT (no tile heap bit needed since copied to host/swapchain) */
    VkImageUsageFlags comp_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                   VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    b.composite_rt.is_rt = 1;
    allocate_image_with_tile_fallback(
        b.composite_rt, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, comp_usage, b.out_width, b.out_height,
        VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    if (b.composite_rt.image == VK_NULL_HANDLE) return false;

    /* Optional outer 32x32 FDM map (95x60 for 3040x1904) — center 85% + all 2D UI kept 1:1 native.
     * M2.7 / NEW-B03: Decoupled from thermal_level >= 2 so NORMAL never forces FDM on. */
    const int want_fdm = b.fdm_requested ||
                         env_truthy("DW8_VK_ENABLE_FDM") || env_truthy("DW8_VK_ENABLE_PERIPHERAL_FDM");
    b.fdm_requested = want_fdm;
    if (b.has_fdm && want_fdm) {
        uint32_t fw = (b.out_width + DW8_VK_FDM_TILE_SIZE - 1u) / DW8_VK_FDM_TILE_SIZE;
        uint32_t fh = (b.out_height + DW8_VK_FDM_TILE_SIZE - 1u) / DW8_VK_FDM_TILE_SIZE;
        allocate_image_with_tile_fallback(
            b.fdm_map, 0u, VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            fw, fh, VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
        if (b.fdm_map.image != VK_NULL_HANDLE && b.dma_ring_ptr && b.xfer_cmd != VK_NULL_HANDLE &&
            b.xfer_cmd_pool != VK_NULL_HANDLE && b.dma_timeline_sem != VK_NULL_HANDLE) {
            const uint32_t fbytes = fw * fh * 2u;
            if (fbytes > 0 && fbytes <= DW8_VK_DMA_RING_BYTES) {
                if (b.dma_ring_cursor + fbytes > DW8_VK_DMA_RING_BYTES) b.dma_ring_cursor = 0;
                const uint32_t foff = b.dma_ring_cursor;
                uint8_t *fp = b.dma_ring_ptr + foff;
                const uint32_t x0 = static_cast<uint32_t>(fw * 0.075f);
                const uint32_t x1 = static_cast<uint32_t>(fw * 0.925f);
                const uint32_t y0 = static_cast<uint32_t>(fh * 0.075f);
                const uint32_t y1 = static_cast<uint32_t>(fh * 0.925f);
                for (uint32_t y = 0; y < fh; ++y) {
                    for (uint32_t x = 0; x < fw; ++x) {
                        const bool center = (x >= x0 && x <= x1 && y >= y0 && y <= y1);
                        const uint8_t d = center ? 255u : 128u; /* 1:1 center 85%, 2x2 outer ring */
                        fp[(y * fw + x) * 2u + 0u] = d;
                        fp[(y * fw + x) * 2u + 1u] = d;
                    }
                }
                b.dma_ring_cursor = (foff + fbytes + 255u) & ~255u;
                b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
                VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);
                transition_image_barrier(b, b.xfer_cmd, b.fdm_map.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkBufferImageCopy fbic{};
                fbic.bufferOffset = foff;
                fbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                fbic.imageExtent = {fw, fh, 1};
                b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, b.fdm_map.image,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &fbic);
                transition_image_barrier(b, b.xfer_cmd, b.fdm_map.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT,
                                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                         VK_ACCESS_2_FRAGMENT_DENSITY_MAP_READ_BIT_EXT);
                b.fdm_map.layout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
                b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);
                uint64_t sv = ++b.dma_timeline_val;
                VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
                cbsi.commandBuffer = b.xfer_cmd;
                VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                sig.semaphore = b.dma_timeline_sem;
                sig.value = sv;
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
                swi.pValues = &sv;
                b.vk.pfn_vkWaitSemaphores(b.device, &swi, 2000000000ULL);
            }
        }
        b.telemetry.fdm_active = (b.fdm_map.image != VK_NULL_HANDLE) ? 1 : 0;
    } else {
        b.telemetry.fdm_active = 0;
    }

    return true;
}

bool init_descriptors_and_builtins(AdrenoBackend &b) {
    /* Set 0: b0=VS UBO, b1=PS UBO */
    VkDescriptorSetLayoutBinding ubo_binds[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dsl0{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl0.bindingCount = 2;
    dsl0.pBindings = ubo_binds;
    if (b.vk.pfn_vkCreateDescriptorSetLayout(b.device, &dsl0, nullptr, &b.set0_ubo_layout) != VK_SUCCESS) return false;

    /* Set 1: b0..b15 = combined image samplers (VS & FS) */
    std::vector<VkDescriptorSetLayoutBinding> samp_binds;
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        samp_binds.push_back({s, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                              VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    }
    VkDescriptorSetLayoutCreateInfo dsl1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl1.bindingCount = static_cast<uint32_t>(samp_binds.size());
    dsl1.pBindings = samp_binds.data();
    if (b.vk.pfn_vkCreateDescriptorSetLayout(b.device, &dsl1, nullptr, &b.set1_samp_layout) != VK_SUCCESS) return false;

    /* Set 2: b0..b4 = dynamic rendering local-read input attachments */
    std::vector<VkDescriptorSetLayoutBinding> lr_binds;
    for (uint32_t i = 0; i < 5u; ++i) {
        lr_binds.push_back({i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    }
    VkDescriptorSetLayoutCreateInfo dsl2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl2.bindingCount = static_cast<uint32_t>(lr_binds.size());
    dsl2.pBindings = lr_binds.data();
    if (b.vk.pfn_vkCreateDescriptorSetLayout(b.device, &dsl2, nullptr, &b.set2_local_layout) != VK_SUCCESS) return false;

    VkDescriptorSetLayout sets[3] = {b.set0_ubo_layout, b.set1_samp_layout, b.set2_local_layout};
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(dw8_vk_push_constants_t)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 3;
    plci.pSetLayouts = sets;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (b.vk.pfn_vkCreatePipelineLayout(b.device, &plci, nullptr, &b.pipeline_layout) != VK_SUCCESS) return false;

    VkDescriptorPoolSize pool_sizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 8192},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 81920},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 20480},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 4096;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = pool_sizes;
    if (b.vk.pfn_vkCreateDescriptorPool(b.device, &dpci, nullptr, &b.desc_pool) != VK_SUCCESS) return false;

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 12.0f;
    b.vk.pfn_vkCreateSampler(b.device, &sci, nullptr, &b.default_sampler);

    const int allow_builtin_fp16 =
        (env_truthy("DW8_VK_ALLOW_FP16") && !env_truthy("DW8_VK_DISABLE_FP16")) ? 1 : 0;
    auto make_builtin = [&](dw8_vk_builtin_spv_kind_t k, VkShaderModule &out_mod) {
        uint32_t *w = nullptr;
        uint32_t wc = 0;
        if (dw8_vk_build_builtin_spv_ex(k, allow_builtin_fp16, &w, &wc) == 0 && w && wc > 0) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = wc * sizeof(uint32_t);
            smci.pCode = w;
            b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &out_mod);
            dw8_vk_free_spv_words(w);
        }
    };
    make_builtin(DW8_VK_BUILTIN_VS_FULLSCREEN_QUAD, b.builtin_vs_quad);
    make_builtin(DW8_VK_BUILTIN_VS_PASSTHRU_RHW, b.builtin_vs_rhw);
    make_builtin(DW8_VK_BUILTIN_FS_BLIT_COPY, b.builtin_ps_copy);
    {
        uint32_t *ffp_w = nullptr;
        uint32_t ffp_wc = 0u;
        if (dw8_vk_build_builtin_spv_ex(DW8_VK_BUILTIN_FS_FFP_MODULATE, allow_builtin_fp16, &ffp_w, &ffp_wc) == 0 &&
            ffp_w && ffp_wc > 0u) {
            auto parsed = std::make_shared<respv::Shader>();
            if (parsed->parse(ffp_w, static_cast<size_t>(ffp_wc) * sizeof(uint32_t), false)) {
                b.builtin_ps_ffp_respv = parsed;
                std::vector<uint32_t> ffp_opaque;
                if (specialize_respv_ps_words(*parsed, DW8_VK_ALPHA_DISABLED, 0u, ffp_opaque) &&
                    !ffp_opaque.empty()) {
                    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                    smci.codeSize = ffp_opaque.size() * sizeof(uint32_t);
                    smci.pCode = ffp_opaque.data();
                    b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &b.builtin_ps_ffp);
                }
            }
            if (b.builtin_ps_ffp == VK_NULL_HANDLE) {
                VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smci.codeSize = ffp_wc * sizeof(uint32_t);
                smci.pCode = ffp_w;
                b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &b.builtin_ps_ffp);
            }
            dw8_vk_free_spv_words(ffp_w);
        }
    }
    make_builtin(DW8_VK_BUILTIN_FS_VCOL, b.builtin_ps_vcol);
    make_builtin(DW8_VK_BUILTIN_FS_WHITE, b.builtin_ps_white);
    make_builtin(DW8_VK_BUILTIN_FS_HEX_DOF_FAST, b.builtin_ps_hexdof);
    /* Legacy 1-RT SGSR2 (enums 10/11) sealed in Phase A; reserved for Phase E dual-RT SGSR2. */
    make_builtin(DW8_VK_BUILTIN_FS_CAS, b.builtin_ps_cas);
    make_builtin(DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS, b.builtin_ps_spatial_cr_cas);

    /* Dedicated post-upscale 256x3 Gamma LUT sampler + pure FP32 SPIR-V 1.5 fragment shader (zero OpTypeFloat 16) */
    {
        VkSamplerCreateInfo gsci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        gsci.magFilter = VK_FILTER_NEAREST;
        gsci.minFilter = VK_FILTER_NEAREST;
        gsci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        gsci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        gsci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        gsci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        gsci.maxLod = 0.0f;
        b.vk.pfn_vkCreateSampler(b.device, &gsci, nullptr, &b.gamma_lut_sampler);

        auto f2u = [](float v) -> uint32_t {
            uint32_t u = 0;
            std::memcpy(&u, &v, 4);
            return u;
        };
        auto opw = [](uint16_t op, uint16_t wc) -> uint32_t {
            return (static_cast<uint32_t>(wc) << 16) | static_cast<uint32_t>(op);
        };
        const uint32_t spv_gamma[] = {
            0x07230203u, 0x00010500u, 0u, 47u, 0u,
            opw(17u /* OpCapability */, 2u), 1u /* Shader */,
            opw(14u /* OpMemoryModel */, 3u), 0u /* Logical */, 1u /* GLSL450 */,
            opw(15u /* OpEntryPoint */, 9u), 4u /* Fragment */, 1u /* %main */, 0x6E69616Du /* "main" */, 0u,
                2u, 3u, 4u, 5u,
            opw(16u /* OpExecutionMode */, 3u), 1u, 7u /* OriginUpperLeft */,
            /* Decorations */
            opw(71u /* OpDecorate */, 4u), 2u, 30u /* Location */, 2u,
            opw(71u /* OpDecorate */, 4u), 3u, 30u /* Location */, 0u,
            opw(71u /* OpDecorate */, 4u), 4u, 34u /* DescriptorSet */, 1u,
            opw(71u /* OpDecorate */, 4u), 4u, 33u /* Binding */, 0u,
            opw(71u /* OpDecorate */, 4u), 5u, 34u /* DescriptorSet */, 1u,
            opw(71u /* OpDecorate */, 4u), 5u, 33u /* Binding */, 1u,
            /* Types & Constants (pure FP32, ZERO OpTypeFloat 16) */
            opw(19u /* OpTypeVoid */, 2u), 6u,
            opw(33u /* OpTypeFunction */, 3u), 7u, 6u,
            opw(22u /* OpTypeFloat */, 3u), 8u, 32u,
            opw(23u /* OpTypeVector */, 4u), 9u, 8u, 2u,
            opw(23u /* OpTypeVector */, 4u), 10u, 8u, 4u,
            opw(32u /* OpTypePointer */, 4u), 11u, 1u /* Input */, 10u,
            opw(32u /* OpTypePointer */, 4u), 12u, 3u /* Output */, 10u,
            opw(25u /* OpTypeImage */, 9u), 13u, 8u, 1u /* 2D */, 0u, 0u, 0u, 1u /* Sampled */, 0u /* Unknown */,
            opw(27u /* OpTypeSampledImage */, 3u), 14u, 13u,
            opw(32u /* OpTypePointer */, 4u), 15u, 0u /* UniformConstant */, 14u,
            opw(43u /* OpConstant */, 4u), 8u, 16u, f2u(0.0f),
            opw(43u /* OpConstant */, 4u), 8u, 17u, f2u(255.0f / 256.0f),
            opw(43u /* OpConstant */, 4u), 8u, 18u, f2u(0.5f / 256.0f),
            opw(43u /* OpConstant */, 4u), 8u, 19u, f2u(0.5f),
            opw(43u /* OpConstant */, 4u), 8u, 20u, f2u(1.0f),
            /* Global Variables */
            opw(59u /* OpVariable */, 4u), 11u, 2u, 1u /* Input */,
            opw(59u /* OpVariable */, 4u), 12u, 3u, 3u /* Output */,
            opw(59u /* OpVariable */, 4u), 15u, 4u, 0u /* UniformConstant */,
            opw(59u /* OpVariable */, 4u), 15u, 5u, 0u /* UniformConstant */,
            /* Function main */
            opw(54u /* OpFunction */, 5u), 6u, 1u, 0u, 7u,
            opw(248u /* OpLabel */, 2u), 21u,
            opw(61u /* OpLoad */, 4u), 10u, 22u, 2u,
            opw(79u /* OpVectorShuffle */, 7u), 9u, 23u, 22u, 22u, 0u, 1u,
            opw(61u /* OpLoad */, 4u), 14u, 24u, 4u,
            opw(88u /* OpImageSampleExplicitLod */, 7u), 10u, 25u, 24u, 23u, 2u /* Lod */, 16u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 26u, 25u, 0u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 27u, 25u, 1u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 28u, 25u, 2u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 29u, 25u, 3u,
            opw(133u /* OpFMul */, 5u), 8u, 30u, 26u, 17u,
            opw(129u /* OpFAdd */, 5u), 8u, 31u, 30u, 18u,
            opw(133u /* OpFMul */, 5u), 8u, 32u, 27u, 17u,
            opw(129u /* OpFAdd */, 5u), 8u, 33u, 32u, 18u,
            opw(133u /* OpFMul */, 5u), 8u, 34u, 28u, 17u,
            opw(129u /* OpFAdd */, 5u), 8u, 35u, 34u, 18u,
            /* Row centers with CLAMP_TO_EDGE: y=0.0 -> 100% row 0 (R), y=0.5 -> 100% row 1 (G), y=1.0 -> 100% row 2 (B) */
            opw(80u /* OpCompositeConstruct */, 5u), 9u, 36u, 31u, 16u,
            opw(80u /* OpCompositeConstruct */, 5u), 9u, 37u, 33u, 19u,
            opw(80u /* OpCompositeConstruct */, 5u), 9u, 38u, 35u, 20u,
            opw(61u /* OpLoad */, 4u), 14u, 39u, 5u,
            opw(88u /* OpImageSampleExplicitLod */, 7u), 10u, 40u, 39u, 36u, 2u /* Lod */, 16u,
            opw(88u /* OpImageSampleExplicitLod */, 7u), 10u, 41u, 39u, 37u, 2u /* Lod */, 16u,
            opw(88u /* OpImageSampleExplicitLod */, 7u), 10u, 42u, 39u, 38u, 2u /* Lod */, 16u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 43u, 40u, 0u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 44u, 41u, 0u,
            opw(81u /* OpCompositeExtract */, 5u), 8u, 45u, 42u, 0u,
            opw(80u /* OpCompositeConstruct */, 7u), 10u, 46u, 43u, 44u, 45u, 29u,
            opw(62u /* OpStore */, 3u), 3u, 46u,
            opw(253u /* OpReturn */, 1u),
            opw(56u /* OpFunctionEnd */, 1u),
        };
        b.gamma_lut_spv_words.assign(spv_gamma, spv_gamma + (sizeof(spv_gamma) / sizeof(spv_gamma[0])));
        VkShaderModuleCreateInfo gsmci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        gsmci.codeSize = sizeof(spv_gamma);
        gsmci.pCode = spv_gamma;
        b.vk.pfn_vkCreateShaderModule(b.device, &gsmci, nullptr, &b.builtin_ps_gamma_lut);
    }
    return true;
}

bool init_device_objects_locked(AdrenoBackend &b) {
    dw8_vk_reset_stream_source_freq();
    /* Load PipelineCache (with 6D .cache.meta verification) + prewarm .dw8spv / .dw8vk / user_learned.dw8vk */
    if (env_truthy("DW8_VK_ENABLE_PREWARM")) {
        dw8_vk_load_prewarm_caches(b.prewarm_dir.c_str());
    }

    ensure_main_pipeline_cache_created(b);

    if (!init_descriptors_and_builtins(b)) return false;

    for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
        FrameSync &f = b.frames[i];
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = b.gfx_qf;
        b.vk.pfn_vkCreateCommandPool(b.device, &cpci, nullptr, &f.cmd_pool);

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = f.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        b.vk.pfn_vkAllocateCommandBuffers(b.device, &cbai, &f.cmd);

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        b.vk.pfn_vkCreateFence(b.device, &fci, nullptr, &f.in_flight);

        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        b.vk.pfn_vkCreateSemaphore(b.device, &sci, nullptr, &f.img_avail);
        b.vk.pfn_vkCreateSemaphore(b.device, &sci, nullptr, &f.render_done);

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = f.dyn_ubo_cap;
        bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &f.dyn_ubo_buf);
        VkMemoryRequirements mr{};
        b.vk.pfn_vkGetBufferMemoryRequirements(b.device, f.dyn_ubo_buf, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type_exact(
            mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
        b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &f.dyn_ubo_mem);
        b.vk.pfn_vkBindBufferMemory(b.device, f.dyn_ubo_buf, f.dyn_ubo_mem, 0);
        b.vk.pfn_vkMapMemory(b.device, f.dyn_ubo_mem, 0, f.dyn_ubo_cap, 0, reinterpret_cast<void **>(&f.dyn_ubo_ptr));

        VkBufferCreateInfo gbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        gbci.size = f.dyn_geom_cap;
        gbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        gbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        b.vk.pfn_vkCreateBuffer(b.device, &gbci, nullptr, &f.dyn_geom_buf);
        VkMemoryRequirements gmr{};
        b.vk.pfn_vkGetBufferMemoryRequirements(b.device, f.dyn_geom_buf, &gmr);
        VkMemoryAllocateInfo gmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        gmai.allocationSize = gmr.size;
        gmai.memoryTypeIndex = find_memory_type_exact(
            gmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
        b.vk.pfn_vkAllocateMemory(b.device, &gmai, nullptr, &f.dyn_geom_mem);
        b.vk.pfn_vkBindBufferMemory(b.device, f.dyn_geom_buf, f.dyn_geom_mem, 0);
        b.vk.pfn_vkMapMemory(b.device, f.dyn_geom_mem, 0, f.dyn_geom_cap, 0, reinterpret_cast<void **>(&f.dyn_geom_ptr));
        f.desc_pool = create_frame_desc_pool(b);
        if (f.desc_pool == VK_NULL_HANDLE) return false;
    }

    /* QF[1] Async DMA Command Pool + 64 MiB WC Staging Ring + Timeline Semaphore */
    {
        VkCommandPoolCreateInfo xci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        xci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        xci.queueFamilyIndex = b.xfer_qf;
        b.vk.pfn_vkCreateCommandPool(b.device, &xci, nullptr, &b.xfer_cmd_pool);

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = b.xfer_cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        b.vk.pfn_vkAllocateCommandBuffers(b.device, &cbai, &b.xfer_cmd);

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = DW8_VK_DMA_RING_BYTES;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &b.dma_ring_buf) == VK_SUCCESS) {
            VkMemoryRequirements mr{};
            b.vk.pfn_vkGetBufferMemoryRequirements(b.device, b.dma_ring_buf, &mr);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = find_memory_type_exact(
                mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
            if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &b.dma_ring_mem) == VK_SUCCESS) {
                b.vk.pfn_vkBindBufferMemory(b.device, b.dma_ring_buf, b.dma_ring_mem, 0);
                b.vk.pfn_vkMapMemory(b.device, b.dma_ring_mem, 0, DW8_VK_DMA_RING_BYTES, 0,
                                     reinterpret_cast<void **>(&b.dma_ring_ptr));
                b.telemetry.async_dma_active = b.has_dedicated_xfer_qf;
            }
        }

        VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        stci.initialValue = 0;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        sci.pNext = &stci;
        b.vk.pfn_vkCreateSemaphore(b.device, &sci, nullptr, &b.dma_timeline_sem);
    }

    if (!create_swapchain_only(b)) return false;
    if (!create_render_targets(b)) return false;

    /* 32-byte static vertex attribute fallback buffer: [0..15]={0,0,0,1}, [16..31]={1,1,1,1} */
    {
        VkBufferCreateInfo dbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        dbci.size = 64u;
        dbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        dbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &dbci, nullptr, &b.dummy_attr_buf) == VK_SUCCESS) {
            VkMemoryRequirements dmr{};
            b.vk.pfn_vkGetBufferMemoryRequirements(b.device, b.dummy_attr_buf, &dmr);
            VkMemoryAllocateInfo dmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            dmai.allocationSize = dmr.size;
            dmai.memoryTypeIndex = find_memory_type_exact(
                dmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
            if (b.vk.pfn_vkAllocateMemory(b.device, &dmai, nullptr, &b.dummy_attr_mem) == VK_SUCCESS) {
                b.vk.pfn_vkBindBufferMemory(b.device, b.dummy_attr_buf, b.dummy_attr_mem, 0);
                float *p = nullptr;
                if (b.vk.pfn_vkMapMemory(b.device, b.dummy_attr_mem, 0, 32u, 0, reinterpret_cast<void **>(&p)) == VK_SUCCESS && p) {
                    p[0] = 0.0f; p[1] = 0.0f; p[2] = 0.0f; p[3] = 1.0f;
                    p[4] = 1.0f; p[5] = 1.0f; p[6] = 1.0f; p[7] = 1.0f;
                    b.vk.pfn_vkUnmapMemory(b.device, b.dummy_attr_mem);
                }
            }
        }
    }

    /* 1x1 white dummy texture transitioned to SHADER_READ_ONLY_OPTIMAL for unbound sampler/local-read slots */
    allocate_image_with_tile_fallback(
        b.dummy_white_tex, 0u,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        1u, 1u, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    if (b.dummy_white_tex.image != VK_NULL_HANDLE && b.dma_ring_ptr) {
        const uint32_t white = 0xFFFFFFFFu;
        std::memcpy(b.dma_ring_ptr, &white, 4);
        b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);
        transition_image_barrier(b, b.xfer_cmd, b.dummy_white_tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageExtent = {1, 1, 1};
        b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, b.dummy_white_tex.image,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        transition_image_barrier(b, b.xfer_cmd, b.dummy_white_tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        b.dummy_white_tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);
        uint64_t sv = ++b.dma_timeline_val;
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbsi.commandBuffer = b.xfer_cmd;
        VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig.semaphore = b.dma_timeline_sem;
        sig.value = sv;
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
        swi.pValues = &sv;
        b.vk.pfn_vkWaitSemaphores(b.device, &swi, 2000000000ULL);
    }

    /* Pass-boundary GPU breadcrumbs: 64 KiB (4096 x 16 B) HOST_VISIBLE|HOST_COHERENT TRANSFER_DST ring */
    {
        const char *bcr_env = std::getenv("DW8_VK_BREADCRUMBS");
        if (bcr_env && bcr_env[0]) {
            int bm = std::atoi(bcr_env);
            b.breadcrumb_mode = (bm <= 0) ? 0 : ((bm >= 2) ? 2 : 1);
        } else {
            b.breadcrumb_mode = 1;
        }
        VkBufferCreateInfo bbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bbci.size = kVkBreadcrumbSlots * sizeof(VkBreadcrumbSlot);
        bbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &bbci, nullptr, &b.breadcrumb_buf) == VK_SUCCESS) {
            VkMemoryRequirements bmr{};
            b.vk.pfn_vkGetBufferMemoryRequirements(b.device, b.breadcrumb_buf, &bmr);
            VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            bmai.allocationSize = bmr.size;
            bmai.memoryTypeIndex = find_memory_type_exact(
                bmr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                b.mem_type_wc);
            if (b.vk.pfn_vkAllocateMemory(b.device, &bmai, nullptr, &b.breadcrumb_mem) == VK_SUCCESS &&
                b.vk.pfn_vkBindBufferMemory(b.device, b.breadcrumb_buf, b.breadcrumb_mem, 0) == VK_SUCCESS &&
                b.vk.pfn_vkMapMemory(b.device, b.breadcrumb_mem, 0, bbci.size, 0,
                                     reinterpret_cast<void **>(&b.breadcrumb_ptr)) == VK_SUCCESS &&
                b.breadcrumb_ptr) {
                std::memset(b.breadcrumb_ptr, 0, bbci.size);
            } else {
                if (b.breadcrumb_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, b.breadcrumb_buf, nullptr);
                if (b.breadcrumb_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, b.breadcrumb_mem, nullptr);
                b.breadcrumb_buf = VK_NULL_HANDLE;
                b.breadcrumb_mem = VK_NULL_HANDLE;
                b.breadcrumb_ptr = nullptr;
            }
        }
        b.breadcrumb_cursor.store(0u, std::memory_order_relaxed);
        b.cpu_draw_ring_head.store(0u, std::memory_order_relaxed);
        std::memset(b.cpu_draw_ring, 0, sizeof(b.cpu_draw_ring));
        if (dw8_crash_register_vk_breadcrumbs) {
            dw8_crash_register_vk_breadcrumbs(b.breadcrumb_ptr, kVkBreadcrumbSlots,
                                              b.cpu_draw_ring, kVkCpuDrawRingCap);
        }
    }

    return true;
}

bool init_device_objects(AdrenoBackend &b) {
    if (!init_device_objects_locked(b)) return false;
    parallel_prewarm_psos(b);
    start_enc_worker(b);
    return true;
}

void destroy_device_objects(AdrenoBackend &b, bool keep_cpu_shadows) {
    if (b.device == VK_NULL_HANDLE) return;
    stop_enc_worker(b);
    if (b.vk.pfn_vkDeviceWaitIdle) b.vk.pfn_vkDeviceWaitIdle(b.device);

    for (auto &kv : b.pso_cache) {
        if (kv.second != VK_NULL_HANDLE) b.vk.pfn_vkDestroyPipeline(b.device, kv.second, nullptr);
    }
    b.pso_cache.clear();

    for (auto &kv : b.shaders) {
        if (kv.second.module != VK_NULL_HANDLE) b.vk.pfn_vkDestroyShaderModule(b.device, kv.second.module, nullptr);
        kv.second.module = VK_NULL_HANDLE;
        for (auto &tkv : kv.second.trimmed_ps_modules) {
            if (tkv.second != VK_NULL_HANDLE) b.vk.pfn_vkDestroyShaderModule(b.device, tkv.second, nullptr);
        }
        kv.second.trimmed_ps_modules.clear();
        for (auto &skv : kv.second.spec_ps_modules) {
            if (skv.second != VK_NULL_HANDLE) b.vk.pfn_vkDestroyShaderModule(b.device, skv.second, nullptr);
        }
        kv.second.spec_ps_modules.clear();
    }
    for (auto &kv : b.prewarm_spv) {
        if (kv.second.module != VK_NULL_HANDLE) b.vk.pfn_vkDestroyShaderModule(b.device, kv.second.module, nullptr);
        kv.second.module = VK_NULL_HANDLE;
    }
    if (!keep_cpu_shadows) {
        b.shaders.clear();
        b.prewarm_spv.clear();
        b.spv_strict_rejections = 0;
        b.spv_jit_fallbacks = 0;
    }

    auto destroy_mod = [&](VkShaderModule &m) {
        if (m != VK_NULL_HANDLE) {
            b.vk.pfn_vkDestroyShaderModule(b.device, m, nullptr);
            m = VK_NULL_HANDLE;
        }
    };
    destroy_mod(b.builtin_vs_quad);
    destroy_mod(b.builtin_vs_rhw);
    destroy_mod(b.builtin_ps_copy);
    destroy_mod(b.builtin_ps_ffp);
    for (auto &fkv : b.builtin_ps_ffp_spec_modules) {
        if (fkv.second != VK_NULL_HANDLE) b.vk.pfn_vkDestroyShaderModule(b.device, fkv.second, nullptr);
    }
    b.builtin_ps_ffp_spec_modules.clear();
    if (!keep_cpu_shadows) {
        b.builtin_ps_ffp_respv.reset();
    }
    destroy_mod(b.builtin_ps_vcol);
    destroy_mod(b.builtin_ps_white);
    destroy_mod(b.builtin_ps_hexdof);
    destroy_mod(b.builtin_ps_sgsr2_conv);
    destroy_mod(b.builtin_ps_sgsr2_up);
    destroy_mod(b.builtin_ps_cas);
    destroy_mod(b.builtin_ps_spatial_cr_cas);
    destroy_mod(b.builtin_ps_gamma_lut);

    if (b.breadcrumb_ptr && b.breadcrumb_mem != VK_NULL_HANDLE) {
        b.vk.pfn_vkUnmapMemory(b.device, b.breadcrumb_mem);
        b.breadcrumb_ptr = nullptr;
    }
    if (b.breadcrumb_buf != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyBuffer(b.device, b.breadcrumb_buf, nullptr);
        b.breadcrumb_buf = VK_NULL_HANDLE;
    }
    if (b.breadcrumb_mem != VK_NULL_HANDLE) {
        b.vk.pfn_vkFreeMemory(b.device, b.breadcrumb_mem, nullptr);
        b.breadcrumb_mem = VK_NULL_HANDLE;
    }

    for (auto &kv : b.sampler_cache) {
        if (kv.second != VK_NULL_HANDLE) b.vk.pfn_vkDestroySampler(b.device, kv.second, nullptr);
    }
    b.sampler_cache.clear();
    if (b.dummy_attr_buf != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyBuffer(b.device, b.dummy_attr_buf, nullptr);
        b.dummy_attr_buf = VK_NULL_HANDLE;
    }
    if (b.dummy_attr_mem != VK_NULL_HANDLE) {
        b.vk.pfn_vkFreeMemory(b.device, b.dummy_attr_mem, nullptr);
        b.dummy_attr_mem = VK_NULL_HANDLE;
    }

    for (auto &kv : b.textures) destroy_texture_obj(b, kv.second);
    if (!keep_cpu_shadows) b.textures.clear();

    for (auto &kv : b.buffers) {
        if (kv.second.mapped && kv.second.mem != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, kv.second.mem);
            kv.second.mapped = nullptr;
        }
        if (kv.second.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, kv.second.buf, nullptr);
        if (kv.second.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, kv.second.mem, nullptr);
        kv.second.buf = VK_NULL_HANDLE;
        kv.second.mem = VK_NULL_HANDLE;
    }
    if (!keep_cpu_shadows) b.buffers.clear();

    destroy_texture_obj(b, b.scene_rt);
    destroy_texture_obj(b, b.scene_depth);
    destroy_texture_obj(b, b.composite_rt);
    destroy_texture_obj(b, b.gamma_out_rt);
    destroy_texture_obj(b, b.gamma_lut_tex);
    if (b.gamma_lut_sampler != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroySampler(b.device, b.gamma_lut_sampler, nullptr);
        b.gamma_lut_sampler = VK_NULL_HANDLE;
    }
    destroy_texture_obj(b, b.fdm_map);
    destroy_texture_obj(b, b.dummy_white_tex);
    destroy_swapchain_only(b);

    if (b.dma_ring_ptr && b.dma_ring_mem != VK_NULL_HANDLE) {
        b.vk.pfn_vkUnmapMemory(b.device, b.dma_ring_mem);
        b.dma_ring_ptr = nullptr;
    }
    if (b.dma_ring_buf != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyBuffer(b.device, b.dma_ring_buf, nullptr);
        b.dma_ring_buf = VK_NULL_HANDLE;
    }
    if (b.dma_ring_mem != VK_NULL_HANDLE) {
        b.vk.pfn_vkFreeMemory(b.device, b.dma_ring_mem, nullptr);
        b.dma_ring_mem = VK_NULL_HANDLE;
    }
    if (b.dma_timeline_sem != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroySemaphore(b.device, b.dma_timeline_sem, nullptr);
        b.dma_timeline_sem = VK_NULL_HANDLE;
    }
    if (b.xfer_cmd_pool != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyCommandPool(b.device, b.xfer_cmd_pool, nullptr);
        b.xfer_cmd_pool = VK_NULL_HANDLE;
    }

    for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
        FrameSync &f = b.frames[i];
        flush_deferred_destroys(b, f);
        for (OverflowDynBuf &ob : f.overflow_ubos) {
            if (ob.ptr && ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, ob.mem);
            if (ob.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, ob.buf, nullptr);
            if (ob.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, ob.mem, nullptr);
        }
        f.overflow_ubos.clear();
        for (OverflowDynBuf &og : f.overflow_geoms) {
            if (og.ptr && og.mem != VK_NULL_HANDLE) b.vk.pfn_vkUnmapMemory(b.device, og.mem);
            if (og.buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, og.buf, nullptr);
            if (og.mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, og.mem, nullptr);
        }
        f.overflow_geoms.clear();
        for (VkDescriptorPool odp : f.overflow_desc_pools) {
            if (odp != VK_NULL_HANDLE) b.vk.pfn_vkDestroyDescriptorPool(b.device, odp, nullptr);
        }
        f.overflow_desc_pools.clear();
        if (f.desc_pool != VK_NULL_HANDLE) {
            b.vk.pfn_vkDestroyDescriptorPool(b.device, f.desc_pool, nullptr);
            f.desc_pool = VK_NULL_HANDLE;
        }
        f.cur_vs_ubo_buf = VK_NULL_HANDLE;
        f.cur_ps_ubo_buf = VK_NULL_HANDLE;
        f.ubo_frame_id = UINT64_MAX;
        if (f.dyn_ubo_ptr && f.dyn_ubo_mem != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, f.dyn_ubo_mem);
            f.dyn_ubo_ptr = nullptr;
        }
        if (f.dyn_ubo_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, f.dyn_ubo_buf, nullptr);
        if (f.dyn_ubo_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, f.dyn_ubo_mem, nullptr);
        if (f.dyn_geom_ptr && f.dyn_geom_mem != VK_NULL_HANDLE) {
            b.vk.pfn_vkUnmapMemory(b.device, f.dyn_geom_mem);
            f.dyn_geom_ptr = nullptr;
        }
        if (f.dyn_geom_buf != VK_NULL_HANDLE) b.vk.pfn_vkDestroyBuffer(b.device, f.dyn_geom_buf, nullptr);
        if (f.dyn_geom_mem != VK_NULL_HANDLE) b.vk.pfn_vkFreeMemory(b.device, f.dyn_geom_mem, nullptr);
        if (f.img_avail != VK_NULL_HANDLE) b.vk.pfn_vkDestroySemaphore(b.device, f.img_avail, nullptr);
        if (f.render_done != VK_NULL_HANDLE) b.vk.pfn_vkDestroySemaphore(b.device, f.render_done, nullptr);
        if (f.in_flight != VK_NULL_HANDLE) b.vk.pfn_vkDestroyFence(b.device, f.in_flight, nullptr);
        if (f.cmd_pool != VK_NULL_HANDLE) b.vk.pfn_vkDestroyCommandPool(b.device, f.cmd_pool, nullptr);
        f.retired_cmds.clear();
        f.dyn_ubo_buf = VK_NULL_HANDLE;
        f.dyn_ubo_mem = VK_NULL_HANDLE;
        f.img_avail = VK_NULL_HANDLE;
        f.render_done = VK_NULL_HANDLE;
        f.in_flight = VK_NULL_HANDLE;
        f.cmd_pool = VK_NULL_HANDLE;
        f.cmd = VK_NULL_HANDLE;
    }

    if (b.default_sampler != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroySampler(b.device, b.default_sampler, nullptr);
        b.default_sampler = VK_NULL_HANDLE;
    }
    if (b.desc_pool != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyDescriptorPool(b.device, b.desc_pool, nullptr);
        b.desc_pool = VK_NULL_HANDLE;
    }
    if (b.pipeline_layout != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyPipelineLayout(b.device, b.pipeline_layout, nullptr);
        b.pipeline_layout = VK_NULL_HANDLE;
    }
    if (b.set0_ubo_layout != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyDescriptorSetLayout(b.device, b.set0_ubo_layout, nullptr);
        b.set0_ubo_layout = VK_NULL_HANDLE;
    }
    if (b.set1_samp_layout != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyDescriptorSetLayout(b.device, b.set1_samp_layout, nullptr);
        b.set1_samp_layout = VK_NULL_HANDLE;
    }
    if (b.set2_local_layout != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyDescriptorSetLayout(b.device, b.set2_local_layout, nullptr);
        b.set2_local_layout = VK_NULL_HANDLE;
    }
    if (b.pipeline_cache != VK_NULL_HANDLE) {
        b.vk.pfn_vkDestroyPipelineCache(b.device, b.pipeline_cache, nullptr);
        b.pipeline_cache = VK_NULL_HANDLE;
    }
    b.vk.pfn_vkDestroyDevice(b.device, nullptr);
    b.device = VK_NULL_HANDLE;
}

bool create_vulkan_device(AdrenoBackend &b) {
    uint32_t qf_cnt = 0;
    b.vk.pfn_vkGetPhysicalDeviceQueueFamilyProperties(b.phys, &qf_cnt, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_cnt);
    b.vk.pfn_vkGetPhysicalDeviceQueueFamilyProperties(b.phys, &qf_cnt, qfs.data());

    b.gfx_qf = 0;
    b.xfer_qf = 0;
    b.has_dedicated_xfer_qf = 0;
    for (uint32_t i = 0; i < qf_cnt; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            b.gfx_qf = i;
            break;
        }
    }
    if (env_truthy("DW8_VK_ENABLE_ASYNC_DMA")) {
        for (uint32_t i = 0; i < qf_cnt; ++i) {
            if (i != b.gfx_qf && (qfs[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) {
                b.xfer_qf = i;
                b.has_dedicated_xfer_qf = 1;
                break;
            }
        }
    }
    if (!b.has_dedicated_xfer_qf) b.xfer_qf = b.gfx_qf;

    uint32_t ext_cnt = 0;
    b.vk.pfn_vkEnumerateDeviceExtensionProperties(b.phys, nullptr, &ext_cnt, nullptr);
    std::vector<VkExtensionProperties> avail_exts(ext_cnt);
    b.vk.pfn_vkEnumerateDeviceExtensionProperties(b.phys, nullptr, &ext_cnt, avail_exts.data());

    auto supports_ext = [&](const char *name) -> bool {
        if (!dw8_vk_is_extension_allowed(name)) return false;
        for (const auto &ep : avail_exts) {
            if (std::strcmp(ep.extensionName, name) == 0) return true;
        }
        return false;
    };

    const char *candidate_exts[] = {
        "VK_KHR_swapchain",
        "VK_KHR_dynamic_rendering",
        "VK_KHR_dynamic_rendering_local_read",
        "VK_KHR_synchronization2",
        "VK_KHR_timeline_semaphore",
        "VK_KHR_maintenance5",
        "VK_QCOM_tile_memory_heap",
        "VK_EXT_fragment_density_map",
        "VK_EXT_device_fault",
        "VK_GOOGLE_display_timing",
    };

    b.has_tile_memory_qcom = 0;
    b.has_local_read = 0;
    b.has_fdm = 0;
    b.has_device_fault = 0;
    b.has_display_timing = 0;
    b.has_maintenance5 = 0;
    b.has_texture_compression_bc = 0;

    std::vector<const char *> enabled_exts;
    for (const char *ext : candidate_exts) {
        if (!supports_ext(ext)) continue;
        if (std::strcmp(ext, "VK_KHR_swapchain") == 0 && b.surface == VK_NULL_HANDLE) continue;
        if (std::strcmp(ext, "VK_QCOM_tile_memory_heap") == 0 && !env_truthy("DW8_VK_ENABLE_TILE_HEAP")) continue;
        if (std::strcmp(ext, "VK_EXT_fragment_density_map") == 0 &&
            !env_truthy("DW8_VK_ENABLE_FDM") && !env_truthy("DW8_VK_ENABLE_PERIPHERAL_FDM")) continue;
        if (std::strcmp(ext, "VK_KHR_dynamic_rendering_local_read") == 0 && !env_truthy("DW8_VK_ENABLE_LOCAL_READ")) continue;
        if (std::strcmp(ext, "VK_GOOGLE_display_timing") == 0 && !env_truthy("DW8_VK_ENABLE_DISPLAY_TIMING")) continue;
        enabled_exts.push_back(ext);
        if (std::strcmp(ext, "VK_QCOM_tile_memory_heap") == 0) b.has_tile_memory_qcom = 1;
        if (std::strcmp(ext, "VK_KHR_dynamic_rendering_local_read") == 0) b.has_local_read = 1;
        if (std::strcmp(ext, "VK_EXT_fragment_density_map") == 0) b.has_fdm = 1;
        if (std::strcmp(ext, "VK_EXT_device_fault") == 0) b.has_device_fault = 1;
        if (std::strcmp(ext, "VK_GOOGLE_display_timing") == 0) b.has_display_timing = 1;
        if (std::strcmp(ext, "VK_KHR_maintenance5") == 0) b.has_maintenance5 = 1;
    }

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2]{};
    uint32_t qci_cnt = 1;
    qcis[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[0].queueFamilyIndex = b.gfx_qf;
    qcis[0].queueCount = 1;
    qcis[0].pQueuePriorities = &q_prio;
    if (b.has_dedicated_xfer_qf) {
        qcis[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[1].queueFamilyIndex = b.xfer_qf;
        qcis[1].queueCount = 1;
        qcis[1].pQueuePriorities = &q_prio;
        qci_cnt = 2;
    }

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;

    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    f13.pNext = &f12;

    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR flocal{};
    flocal.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR;
    flocal.dynamicRenderingLocalRead = VK_TRUE;

    bool chain_local_read_pnext = (b.has_local_read != 0);
    if (chain_local_read_pnext && b.vk.pfn_vkEnumerateInstanceLayerProperties) {
        const bool val_active = env_truthy("DW8_VK_VALIDATION") || (std::getenv("VK_INSTANCE_LAYERS") != nullptr);
        if (val_active) {
            uint32_t lcnt = 0;
            b.vk.pfn_vkEnumerateInstanceLayerProperties(&lcnt, nullptr);
            std::vector<VkLayerProperties> lprops(lcnt);
            if (lcnt > 0) b.vk.pfn_vkEnumerateInstanceLayerProperties(&lcnt, lprops.data());
            for (const auto &lp : lprops) {
                if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0 &&
                    lp.specVersion < VK_MAKE_API_VERSION(0, 1, 3, 277)) {
                    chain_local_read_pnext = false;
                    break;
                }
            }
        }
    }

    VkPhysicalDeviceTileMemoryHeapFeaturesQCOM ftile{};
    ftile.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM;
    ftile.tileMemoryHeap = VK_TRUE;

    VkPhysicalDeviceFaultFeaturesEXT ffault{};
    ffault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
    bool enable_fault_feat = false;
    if (b.has_device_fault && b.vk.pfn_vkGetPhysicalDeviceFeatures2) {
        VkPhysicalDeviceFaultFeaturesEXT qfault{};
        qfault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 qf2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        qf2.pNext = &qfault;
        b.vk.pfn_vkGetPhysicalDeviceFeatures2(b.phys, &qf2);
        if (qfault.deviceFault) {
            ffault.deviceFault = VK_TRUE;
            enable_fault_feat = true;
        }
    }

    void *pnext_head = &f13;
    if (chain_local_read_pnext) {
        flocal.pNext = pnext_head;
        pnext_head = &flocal;
    }
    if (b.has_tile_memory_qcom) {
        ftile.pNext = pnext_head;
        pnext_head = &ftile;
    }
    if (enable_fault_feat) {
        ffault.pNext = pnext_head;
        pnext_head = &ffault;
    }

    VkPhysicalDeviceFeatures2 qf2_avail{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    if (b.vk.pfn_vkGetPhysicalDeviceFeatures2) {
        b.vk.pfn_vkGetPhysicalDeviceFeatures2(b.phys, &qf2_avail);
    }
    const bool enable_bc_feat = (qf2_avail.features.textureCompressionBC == VK_TRUE);
    b.has_texture_compression_bc = enable_bc_feat ? 1 : 0;

    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = pnext_head;
    f2.features.samplerAnisotropy = qf2_avail.features.samplerAnisotropy ? VK_TRUE : VK_FALSE;
    f2.features.depthClamp = qf2_avail.features.depthClamp ? VK_TRUE : VK_FALSE;
    f2.features.independentBlend = qf2_avail.features.independentBlend ? VK_TRUE : VK_FALSE;
    f2.features.shaderClipDistance = qf2_avail.features.shaderClipDistance ? VK_TRUE : VK_FALSE;
    f2.features.fillModeNonSolid = qf2_avail.features.fillModeNonSolid ? VK_TRUE : VK_FALSE;
    f2.features.wideLines = qf2_avail.features.wideLines ? VK_TRUE : VK_FALSE;
    f2.features.largePoints = qf2_avail.features.largePoints ? VK_TRUE : VK_FALSE;
    f2.features.logicOp = qf2_avail.features.logicOp ? VK_TRUE : VK_FALSE;
    f2.features.dualSrcBlend = qf2_avail.features.dualSrcBlend ? VK_TRUE : VK_FALSE;
    f2.features.fragmentStoresAndAtomics = qf2_avail.features.fragmentStoresAndAtomics ? VK_TRUE : VK_FALSE;
    f2.features.vertexPipelineStoresAndAtomics = qf2_avail.features.vertexPipelineStoresAndAtomics ? VK_TRUE : VK_FALSE;
    if (enable_bc_feat) {
        f2.features.textureCompressionBC = VK_TRUE;
    }

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = qci_cnt;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    dci.ppEnabledExtensionNames = enabled_exts.data();

    if (b.vk.pfn_vkCreateDevice(b.phys, &dci, nullptr, &b.device) != VK_SUCCESS) {
        return false;
    }
    resolve_device_procs(b.vk, b.device);
    b.vk.pfn_vkGetDeviceQueue(b.device, b.gfx_qf, 0, &b.gfx_queue);
    b.vk.pfn_vkGetDeviceQueue(b.device, b.xfer_qf, 0, &b.xfer_queue);

    b.vk.pfn_vkGetPhysicalDeviceMemoryProperties(b.phys, &b.mem_props);
    for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags pf = b.mem_props.memoryTypes[i].propertyFlags;
        if (b.mem_type_tile_qcom < 0 && (pf & VK_MEMORY_PROPERTY_TILE_MEMORY_BIT_QCOM)) {
            b.mem_type_tile_qcom = static_cast<int>(i);
        }
        if (b.mem_type_lazy < 0 && (pf & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) {
            b.mem_type_lazy = static_cast<int>(i);
        }
        if (b.mem_type_dev_local < 0 && (pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            b.mem_type_dev_local = static_cast<int>(i);
        }
        if (b.mem_type_wc < 0 &&
            (pf & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            b.mem_type_wc = static_cast<int>(i);
        }
    }

    /* Select D24_UNORM_S8_UINT strictly when supported by physical device */
    VkFormatProperties fp{};
    b.vk.pfn_vkGetPhysicalDeviceFormatProperties(b.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
        b.depth_vk_fmt = VK_FORMAT_D24_UNORM_S8_UINT;
    } else {
        b.depth_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    }

    b.telemetry.driver_version = b.phys_props.driverVersion;
    b.telemetry.depth_vk_format = static_cast<uint32_t>(b.depth_vk_fmt);
    b.telemetry.local_read_active = b.has_local_read;
    b.telemetry.tile_heap_qcom_active = b.has_tile_memory_qcom;
    return true;
}

} /* namespace */

AdrenoBackend &backend() {
    return g_backend;
}

VkDescriptorPool create_frame_desc_pool(AdrenoBackend &b) {
    VkDescriptorPoolSize pool_sizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 327680},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 65536},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 32768;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = pool_sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (b.vk.pfn_vkCreateDescriptorPool(b.device, &dpci, nullptr, &pool) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return pool;
}

bool SpscEncRing::init(uint32_t cap) {
    if (buf) return true;
    capacity = cap ? cap : DW8_VK_ENC_RING_BYTES;
    buf = static_cast<uint8_t *>(std::calloc(1, capacity));
    write_pos.store(0, std::memory_order_relaxed);
    read_pos.store(0, std::memory_order_relaxed);
    return buf != nullptr;
}

void SpscEncRing::shutdown() {
    std::free(buf);
    buf = nullptr;
    write_pos.store(0, std::memory_order_relaxed);
    read_pos.store(0, std::memory_order_relaxed);
}

bool SpscEncRing::push_packet(uint16_t op, const void *payload, uint16_t payload_bytes) {
    if (!buf) return false;
    const uint32_t pkt_sz = (4u + payload_bytes + 3u) & ~3u;
    const uint32_t w = write_pos.load(std::memory_order_relaxed);
    const uint32_t r = read_pos.load(std::memory_order_acquire);
    const uint32_t used = w - r;
    if (used + pkt_sz > capacity) return false;
    uint32_t idx = w & (capacity - 1u);
    if (idx + pkt_sz > capacity) {
        /* Wrap marker */
        uint32_t hdr = 0xFFFF0000u;
        std::memcpy(buf + idx, &hdr, 4);
        write_pos.store(w + (capacity - idx), std::memory_order_release);
        return push_packet(op, payload, payload_bytes);
    }
    uint32_t hdr = (static_cast<uint32_t>(payload_bytes) << 16) | op;
    std::memcpy(buf + idx, &hdr, 4);
    if (payload_bytes && payload) std::memcpy(buf + idx + 4, payload, payload_bytes);
    write_pos.store(w + pkt_sz, std::memory_order_release);
    return true;
}

bool SpscEncRing::pop_packet(uint16_t &out_op, void *out_payload, uint16_t &out_bytes, uint16_t max_bytes) {
    if (!buf) return false;
    uint32_t r = read_pos.load(std::memory_order_relaxed);
    const uint32_t w = write_pos.load(std::memory_order_acquire);
    if (r == w) return false;
    uint32_t idx = r & (capacity - 1u);
    uint32_t hdr = 0;
    std::memcpy(&hdr, buf + idx, 4);
    if (hdr == 0xFFFF0000u) {
        read_pos.store(r + (capacity - idx), std::memory_order_release);
        return pop_packet(out_op, out_payload, out_bytes, max_bytes);
    }
    out_op = static_cast<uint16_t>(hdr & 0xFFFFu);
    out_bytes = static_cast<uint16_t>(hdr >> 16);
    const uint32_t pkt_sz = (4u + out_bytes + 3u) & ~3u;
    if (out_bytes > 0 && out_payload && out_bytes <= max_bytes) {
        std::memcpy(out_payload, buf + idx + 4, out_bytes);
    }
    read_pos.store(r + pkt_sz, std::memory_order_release);
    return true;
}

uint32_t find_memory_type_exact(uint32_t type_bits, VkMemoryPropertyFlags req_flags, int prefer_idx) {
    AdrenoBackend &b = backend();
    if (prefer_idx >= 0 && prefer_idx < static_cast<int>(b.mem_props.memoryTypeCount) &&
        ((type_bits >> prefer_idx) & 1u)) {
        return static_cast<uint32_t>(prefer_idx);
    }
    for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
        if (((type_bits >> i) & 1u) &&
            (b.mem_props.memoryTypes[i].propertyFlags & req_flags) == req_flags) {
            return i;
        }
    }
    for (uint32_t i = 0; i < b.mem_props.memoryTypeCount; ++i) {
        if ((type_bits >> i) & 1u) return i;
    }
    return 0;
}

bool is_bc_vk_format(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC2_UNORM_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK:
        return true;
    default:
        return false;
    }
}

VkFormat srgb_counterpart_format(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_B8G8R8A8_UNORM:       return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_UNORM:       return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK:      return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK:      return VK_FORMAT_BC3_SRGB_BLOCK;
    default:                             return VK_FORMAT_UNDEFINED;
    }
}

bool native_bc_enabled(const AdrenoBackend &b) {
    if (!b.has_texture_compression_bc) return false;
    return env_truthy("DW8_VK_NATIVE_BC") != 0;
}

static VkComponentMapping compute_d3d_tex_swizzle(const TextureObj &tex, VkFormat fmt) {
    const dw8_d3d9_fmt_info_t *finfo = dw8_d3d9_fmt_lookup(tex.d3d_fmt);
    if (finfo && finfo->needs_ati2_rg_swizzle && is_bc_vk_format(fmt)) {
        /* D3D9 ATI2 / 3Dc on BC5: block0 (Vulkan R) = Y (Green), block1 (Vulkan G) = X (Red), B=1, A=1 */
        return {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
    } else if (tex.d3d_fmt == DW8_D3DFMT_ATI1 && fmt == VK_FORMAT_BC4_UNORM_BLOCK) {
        /* D3D9 ATI1 on BC4: (R, 0, 0, 1) */
        return {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ZERO,
                VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
    } else if (tex.d3d_fmt == DW8_D3DFMT_A8 && fmt == VK_FORMAT_R8_UNORM) { /* D3DFMT_A8 -> (0,0,0,A) */
        return {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
    } else if ((tex.d3d_fmt == DW8_D3DFMT_L8 || tex.d3d_fmt == DW8_D3DFMT_P8 || tex.d3d_fmt == DW8_D3DFMT_L16) &&
               (fmt == VK_FORMAT_R8_UNORM || fmt == VK_FORMAT_R16_UNORM)) { /* L8/P8/L16 -> (L,L,L,1) */
        return {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
    } else if (tex.d3d_fmt == DW8_D3DFMT_A8L8 && fmt == VK_FORMAT_R8G8_UNORM) { /* D3DFMT_A8L8 -> (L,L,L,A) */
        return {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
    } else if (tex.d3d_fmt == DW8_D3DFMT_A4L4 && fmt == VK_FORMAT_R4G4_UNORM_PACK8) { /* A4L4 -> (L,L,L,A) */
        return {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_G,
                VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R};
    } else if ((tex.d3d_fmt == DW8_D3DFMT_X8R8G8B8 || tex.d3d_fmt == DW8_D3DFMT_X8B8G8R8 ||
                tex.d3d_fmt == DW8_D3DFMT_X1R5G5B5 || tex.d3d_fmt == DW8_D3DFMT_X4R4G4B4) && !tex.is_rt) {
        return {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE};
    }
    return {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
}

static uint32_t compute_contiguous_uploaded_mips(const TextureObj &tex) {
    uint32_t mask = tex.uploaded_mip_mask;
    if (tex.is_cube) {
        mask = tex.face_uploaded_mip_mask[0] & tex.face_uploaded_mip_mask[1] &
               tex.face_uploaded_mip_mask[2] & tex.face_uploaded_mip_mask[3] &
               tex.face_uploaded_mip_mask[4] & tex.face_uploaded_mip_mask[5];
    }
    uint32_t cnt = 0u;
    while (cnt < tex.levels && cnt < 32u && ((mask >> cnt) & 1u) != 0u) {
        cnt++;
    }
    return (cnt > 0u) ? cnt : 1u;
}

void refresh_texture_view_mip_clamp(AdrenoBackend &b, TextureObj &tex) {
    if (tex.is_rt || tex.is_depth || tex.image == VK_NULL_HANDLE || tex.levels <= 1u) return;
    const uint32_t new_levels = compute_contiguous_uploaded_mips(tex);
    if (new_levels == tex.active_view_levels) return;

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = tex.image;
    ivci.viewType = tex.is_cube ? VK_IMAGE_VIEW_TYPE_CUBE
                                : (tex.is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D);
    ivci.format = tex.vk_fmt;
    ivci.components = compute_d3d_tex_swizzle(tex, tex.vk_fmt);
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, new_levels, 0, tex.array_layers ? tex.array_layers : 1u};

    VkImageView new_view = VK_NULL_HANDLE;
    if (b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &new_view) != VK_SUCCESS || new_view == VK_NULL_HANDLE) {
        return;
    }

    VkImageView new_srgb = VK_NULL_HANDLE;
    const VkFormat srgb_fmt = srgb_counterpart_format(tex.vk_fmt);
    if (tex.view_srgb != VK_NULL_HANDLE && srgb_fmt != VK_FORMAT_UNDEFINED) {
        ivci.format = srgb_fmt;
        (void)b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &new_srgb);
    }

    FrameSync &fs = b.frames[b.cur_frame];
    if (tex.view != VK_NULL_HANDLE) fs.deferred_views.push_back(tex.view);
    if (tex.view_srgb != VK_NULL_HANDLE) fs.deferred_views.push_back(tex.view_srgb);
    tex.view = new_view;
    tex.view_srgb = new_srgb;
    tex.active_view_levels = new_levels;
    invalidate_all_cached_descriptors(b);
}

uint64_t vk_fmt_level_bytes(VkFormat fmt, uint32_t w, uint32_t h, uint32_t d,
                            uint32_t *out_row_bytes, uint32_t *out_rows_per_slice) {
    if (w == 0u || h == 0u) {
        if (out_row_bytes) *out_row_bytes = 0u;
        if (out_rows_per_slice) *out_rows_per_slice = 0u;
        return 0ULL;
    }
    const uint64_t eff_d = d ? static_cast<uint64_t>(d) : 1ULL;
    if (is_bc_vk_format(fmt)) {
        const uint32_t blk_bytes =
            (fmt == VK_FORMAT_BC1_RGB_UNORM_BLOCK  || fmt == VK_FORMAT_BC1_RGB_SRGB_BLOCK ||
             fmt == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || fmt == VK_FORMAT_BC1_RGBA_SRGB_BLOCK ||
             fmt == VK_FORMAT_BC4_UNORM_BLOCK      || fmt == VK_FORMAT_BC4_SNORM_BLOCK)
                ? 8u
                : 16u;
        const uint32_t bx = (w + 3u) / 4u;
        const uint32_t by = (h + 3u) / 4u;
        const uint32_t row_bytes = bx * blk_bytes;
        if (out_row_bytes) *out_row_bytes = row_bytes;
        if (out_rows_per_slice) *out_rows_per_slice = by;
        return static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(by) * eff_d;
    }
    uint32_t bpp = 4u;
    switch (fmt) {
    case VK_FORMAT_R4G4_UNORM_PACK8:
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_S8_UINT:
        bpp = 1u;
        break;
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_D16_UNORM:
        bpp = 2u;
        break;
    case VK_FORMAT_R8G8B8_UNORM:
    case VK_FORMAT_B8G8R8_UNORM:
        bpp = 3u;
        break;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        bpp = 8u;
        break;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        bpp = 16u;
        break;
    default:
        bpp = 4u;
        break;
    }
    const uint32_t row_bytes = w * bpp;
    if (out_row_bytes) *out_row_bytes = row_bytes;
    if (out_rows_per_slice) *out_rows_per_slice = h;
    return static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(h) * eff_d;
}

uint32_t allocate_image_with_tile_fallback(TextureObj &tex, VkImageCreateFlags flags,
                                           VkImageUsageFlags usage, uint32_t w, uint32_t h,
                                           VkFormat fmt, VkImageAspectFlags aspect,
                                           uint32_t depth, uint32_t array_layers,
                                           VkImageType img_type, VkImageViewType view_type) {
    AdrenoBackend &b = backend();
    /* Never pass MUTABLE_FORMAT_BIT with TILE_MEMORY_BIT_QCOM */
    if (usage & VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) {
        flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    uint32_t max_mips = 1u;
    const uint32_t eff_d = depth ? depth : 1u;
    if (!tex.is_rt && !tex.is_depth &&
        !(usage & VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) &&
        (w > 1u || h > 1u || (tex.is_3d && eff_d > 1u))) {
        uint32_t dim = (w > h) ? w : h;
        if (tex.is_3d && eff_d > dim) dim = eff_d;
        while (dim > 1u) {
            dim >>= 1;
            max_mips++;
        }
    }
    uint32_t eff_mips = tex.levels ? tex.levels : 1u;
    if (eff_mips > max_mips) eff_mips = max_mips;
    if (eff_mips == 0u) eff_mips = 1u;
    tex.levels = eff_mips;

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = flags;
    ici.imageType = img_type;
    ici.format = fmt;
    ici.extent = {w, h, eff_d};
    ici.mipLevels = eff_mips;
    ici.arrayLayers = array_layers ? array_layers : 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    /* On Lavapipe host without QCOM_tile_memory_heap, strip non-core usage bit before vkCreateImage */
    if (!b.has_tile_memory_qcom) {
        ici.usage &= ~VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM;
    }

    const VkFormat srgb_fmt = srgb_counterpart_format(fmt);
    const bool want_srgb_view = (srgb_fmt != VK_FORMAT_UNDEFINED) &&
                                !(usage & VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) &&
                                ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0u);
    VkFormat fmt_list[2] = { fmt, srgb_fmt };
    VkImageFormatListCreateInfo ifl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    /* Real-hardware Adreno 840 (driver 0842.31) bug: attaching VkImageFormatListCreateInfo
     * on B8G8R8A8_UNORM + MUTABLE_FORMAT_BIT causes B8G8R8A8_SRGB image views to silently
     * skip hardware sRGB-to-linear sampling decode (128->128 instead of 128->55) and sRGB
     * clear encoding, producing double-sRGB washed-out DoF blur and crushed HDR auto-exposure.
     * Omitting the optional format list while keeping MUTABLE_FORMAT_BIT restores exact
     * hardware sRGB decode (128->55) and is 100% valid core Vulkan 1.4. */
    const bool attach_fmt_list = want_srgb_view &&
                                 (env_truthy("DW8_VK_ENABLE_IMAGE_FORMAT_LIST") != 0);
    if (attach_fmt_list) {
        ifl.viewFormatCount = 2;
        ifl.pViewFormats = fmt_list;
        ici.pNext = &ifl;
    }

    if (b.vk.pfn_vkCreateImage(b.device, &ici, nullptr, &tex.image) != VK_SUCCESS) {
        return 0;
    }

    VkMemoryRequirements2 mr2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    VkTileMemoryRequirementsQCOM tile_mr{VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM};
    if (b.has_tile_memory_qcom && b.vk.pfn_vkGetImageMemoryRequirements2) {
        mr2.pNext = &tile_mr;
        VkImageMemoryRequirementsInfo2 imri{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        imri.image = tex.image;
        b.vk.pfn_vkGetImageMemoryRequirements2(b.device, &imri, &mr2);
    } else {
        b.vk.pfn_vkGetImageMemoryRequirements(b.device, tex.image, &mr2.memoryRequirements);
    }

    uint32_t eff_bits = mr2.memoryRequirements.memoryTypeBits;
    if (eff_bits == 0) eff_bits = mr2.memoryRequirements.memoryTypeBits;

    /* P0-1: Only bind to TILE_MEMORY_QCOM when image explicitly requested TILE_MEMORY_BIT_QCOM
     * AND DW8_VK_ENABLE_TILE_HEAP=1; only bind to LAZILY_ALLOCATED for TRANSIENT_ATTACHMENT images. */
    uint32_t chosen_type = 0;
    const bool allow_tile_alloc = b.has_tile_memory_qcom &&
                                  ((usage & VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) != 0u) &&
                                  env_truthy("DW8_VK_ENABLE_TILE_HEAP");
    const bool allow_lazy_alloc = ((usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0u);
    if (allow_tile_alloc && b.mem_type_tile_qcom >= 0 && ((eff_bits >> b.mem_type_tile_qcom) & 1u)) {
        chosen_type = static_cast<uint32_t>(b.mem_type_tile_qcom);
        tex.uses_tile_heap = 1;
    } else if (allow_lazy_alloc && b.mem_type_lazy >= 0 && ((eff_bits >> b.mem_type_lazy) & 1u)) {
        chosen_type = static_cast<uint32_t>(b.mem_type_lazy);
    } else {
        chosen_type = find_memory_type_exact(eff_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.mem_type_dev_local);
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr2.memoryRequirements.size;
    mai.memoryTypeIndex = chosen_type;
    if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &tex.mem) != VK_SUCCESS) {
        return 0;
    }
    b.vk.pfn_vkBindImageMemory(b.device, tex.image, tex.mem, 0);

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = tex.image;
    ivci.viewType = view_type;
    ivci.format = fmt;
    ivci.components = compute_d3d_tex_swizzle(tex, fmt);
    const uint32_t init_view_levels = (!tex.is_rt && !tex.is_depth)
                                          ? compute_contiguous_uploaded_mips(tex)
                                          : eff_mips;
    tex.active_view_levels = init_view_levels;
    ivci.subresourceRange = {aspect, 0, init_view_levels, 0, array_layers ? array_layers : 1u};
    b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &tex.view);

    tex.sample_view = VK_NULL_HANDLE;
    if (tex.is_depth || (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageViewCreateInfo svci = ivci;
        svci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (is_depth_texture_format(tex.d3d_fmt)) {
            /* D3D9 INTZ / DF24 / DF16 / RAWZ broadcast depth across all RGBA channels */
            svci.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                               VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R};
        }
        b.vk.pfn_vkCreateImageView(b.device, &svci, nullptr, &tex.sample_view);
    }

    tex.view_srgb = VK_NULL_HANDLE;
    if (want_srgb_view) {
        ivci.format = fmt_list[1];
        b.vk.pfn_vkCreateImageView(b.device, &ivci, nullptr, &tex.view_srgb);
    }

    tex.width = w;
    tex.height = h;
    tex.depth = depth ? depth : 1u;
    tex.array_layers = array_layers ? array_layers : 1u;
    tex.vk_fmt = fmt;
    tex.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    tex.selected_mem_type = chosen_type;
    return chosen_type;
}

struct EncCmdStateCache {
    bool valid = false;
    uint64_t pipe_u64 = 0ULL;
    VkViewport vp{};
    VkRect2D scissor{};
    float db_const = 0.0f;
    float db_clamp = 0.0f;
    float db_slope = 0.0f;
    uint32_t stencil_ref = 0u;
    float blend_consts[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t stencil_cmp_mask = 0xFFFFFFFFu;
    uint32_t stencil_wr_mask = 0xFFFFFFFFu;
    uint64_t dummy_vb_u64 = 0ULL;
    uint64_t sets_u64[3] = {0ULL, 0ULL, 0ULL};
    uint32_t dyn_offs[2] = {0u, 0u};
};

static thread_local EncCmdStateCache g_enc_cmd_cache[DW8_VK_MAX_FRAMES_IN_FLIGHT];

static void enc_execute_packet(AdrenoBackend &b, uint16_t op, const uint8_t *payload) {
    switch (op) {
    case ENC_OP_BEGIN_FRAME: {
        const auto *p = reinterpret_cast<const EncBeginFramePayload *>(payload);
        if (p->frame_idx < DW8_VK_MAX_FRAMES_IN_FLIGHT) {
            g_enc_cmd_cache[p->frame_idx] = EncCmdStateCache{};
        }
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        b.vk.pfn_vkBeginCommandBuffer(b.frames[p->frame_idx].cmd, &cbbi);
        break;
    }
    case ENC_OP_IMG_BARRIER: {
        const auto *p = reinterpret_cast<const EncImgBarrierPayload *>(payload);
    VkImageMemoryBarrier2 imb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        imb.srcStageMask = p->src_stage;
        imb.srcAccessMask = p->src_access;
        imb.dstStageMask = p->dst_stage;
        imb.dstAccessMask = p->dst_access;
        imb.oldLayout = static_cast<VkImageLayout>(p->old_layout);
        imb.newLayout = static_cast<VkImageLayout>(p->new_layout);
        imb.srcQueueFamilyIndex = p->src_qf;
        imb.dstQueueFamilyIndex = p->dst_qf;
        imb.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->image_u64));
        imb.subresourceRange = {p->aspect, 0, VK_REMAINING_MIP_LEVELS, p->base_layer, p->layer_count ? p->layer_count : 1u};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &imb;
        b.vk.pfn_vkCmdPipelineBarrier2(b.frames[p->frame_idx].cmd, &di);
        break;
    }
    case ENC_OP_BLIT_IMAGE: {
        const auto *p = reinterpret_cast<const EncBlitImagePayload *>(payload);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[0] = {p->sx0, p->sy0, 0};
        blit.srcOffsets[1] = {p->sw, p->sh, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {p->dx0, p->dy0, 0};
        blit.dstOffsets[1] = {p->dw, p->dh, 1};
        b.vk.pfn_vkCmdBlitImage(
            b.frames[p->frame_idx].cmd,
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->src_img_u64)),
            static_cast<VkImageLayout>(p->src_layout),
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->dst_img_u64)),
            static_cast<VkImageLayout>(p->dst_layout),
            1, &blit, p->filter == 1u ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        break;
    }
    case ENC_OP_COPY_IMAGE: {
        const auto *p = reinterpret_cast<const EncCopyImagePayload *>(payload);
        VkImageCopy region{};
        region.srcSubresource = {p->aspect, 0, 0, 1};
        region.srcOffset = {p->src_x, p->src_y, 0};
        region.dstSubresource = {p->aspect, 0, 0, 1};
        region.dstOffset = {p->dst_x, p->dst_y, 0};
        region.extent = {p->w, p->h, 1};
        if (b.vk.pfn_vkCmdCopyImage && p->w > 0u && p->h > 0u) {
            b.vk.pfn_vkCmdCopyImage(
                b.frames[p->frame_idx].cmd,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->src_img_u64)),
                static_cast<VkImageLayout>(p->src_layout),
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->dst_img_u64)),
                static_cast<VkImageLayout>(p->dst_layout),
                1, &region);
        }
        break;
    }
    case ENC_OP_COPY_BUF_TO_IMG: {
        const auto *p = reinterpret_cast<const EncCopyBufToImgPayload *>(payload);
        if (b.vk.pfn_vkCmdCopyBufferToImage && p->buf_u64 != 0 && p->img_u64 != 0 && p->w > 0u && p->h > 0u) {
            VkBufferImageCopy bic{};
            bic.bufferOffset = p->buf_off;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {p->w, p->h, 1};
            b.vk.pfn_vkCmdCopyBufferToImage(
                b.frames[p->frame_idx].cmd,
                reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(p->buf_u64)),
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->img_u64)),
                static_cast<VkImageLayout>(p->dst_layout),
                1, &bic);
        }
        break;
    }
    case ENC_OP_BEGIN_RENDERING: {
        const auto *p = reinterpret_cast<const EncBeginRenderingPayload *>(payload);
        if (p->frame_idx < DW8_VK_MAX_FRAMES_IN_FLIGHT) {
            g_enc_cmd_cache[p->frame_idx] = EncCmdStateCache{};
        }
        VkCommandBuffer cmd = b.frames[p->frame_idx].cmd;
        /* Strictly BEFORE vkCmdBeginRendering (outside Render Pass -> VUID-vkCmdFillBuffer-renderpass safe) */
        if (p->has_bcr && b.breadcrumb_mode > 0) {
            emit_breadcrumb_fill(b, cmd, p->bcr_slot_idx, p->bcr_frame_stage,
                                 p->bcr_pass_rt_mask, p->bcr_vs_hash32, 0u);
        }
        VkRenderingAttachmentInfo color_atts[4]{};
        const uint32_t rc = std::min<uint32_t>(p->rt_count, 4u);
        for (uint32_t i = 0; i < rc; ++i) {
            color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            color_atts[i].imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(p->color_view_u64[i]));
            color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color_atts[i].loadOp = p->clear_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if (p->clear_color) {
                for (uint32_t c = 0; c < 4u; ++c) {
                    color_atts[i].clearValue.color.float32[c] = p->clear_rgba[c];
                }
            }
        }

        VkRenderingAttachmentInfo depth_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth_att.imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(p->depth_view_u64));
        depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_att.loadOp = p->clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth_att.clearValue.depthStencil = {p->clear_depth ? p->clear_z : 1.0f,
                                             p->clear_stencil ? p->clear_s : 0u};
        depth_att.storeOp = p->discard_depth_store
                                ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                : VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo stencil_att = depth_att;
        stencil_att.loadOp = p->clear_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {p->rw, p->rh}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = rc;
        ri.pColorAttachments = rc ? color_atts : nullptr;
        ri.pDepthAttachment = (p->depth_view_u64 != 0) ? &depth_att : nullptr;
        ri.pStencilAttachment = (p->depth_view_u64 != 0 && p->has_stencil != 0) ? &stencil_att : nullptr;
        b.vk.pfn_vkCmdBeginRendering(cmd, &ri);
        break;
    }
    case ENC_OP_END_RENDERING: {
        const auto *p = reinterpret_cast<const EncEndRenderingPayload *>(payload);
        VkCommandBuffer cmd = b.frames[p->frame_idx].cmd;
        b.vk.pfn_vkCmdEndRendering(cmd);
        /* Strictly AFTER vkCmdEndRendering (outside Render Pass -> VUID-vkCmdFillBuffer-renderpass safe) */
        if (p->has_bcr && b.breadcrumb_mode > 0) {
            emit_breadcrumb_fill(b, cmd, p->bcr_slot_idx, p->bcr_frame_stage,
                                 p->bcr_pass_rt_mask, p->bcr_vs_hash32, p->bcr_ps_or_draws);
        }
        break;
    }
    case ENC_OP_CLEAR: {
        const auto *p = reinterpret_cast<const EncClearPayload *>(payload);
        const uint32_t rcnt = std::min<uint32_t>(p->rect_cnt, kEncMaxClearRects);
        if (p->att_cnt > 0u && rcnt > 0u) {
            g_vk_clear_ops.fetch_add(1ULL, std::memory_order_relaxed);
            VkCommandBuffer cmd = b.frames[p->frame_idx].cmd;
            if (rcnt >= 2u) {
                g_vk_multi_rect_clears.fetch_add(1ULL, std::memory_order_relaxed);
                b.vk.pfn_vkCmdClearAttachments(cmd, p->att_cnt, p->atts, rcnt, p->rects);
            } else if (rcnt == 1u &&
                       env_truthy("DW8_VK_VALIDATION") != 0 &&
                       env_truthy("DW8_VK_VVL_SPLIT_CLEAR_RECTS") != 0 &&
                       p->rects[0].rect.extent.height >= 2u) {
                /* Exercise 2P horizontal split-screen VkClearRect[2] path under Khronos VVL
                 * (mathematically pixel-identical partition of p->rects[0]). */
                const VkClearRect &r0 = p->rects[0];
                const uint32_t h_top = r0.rect.extent.height / 2u;
                const uint32_t h_bot = r0.rect.extent.height - h_top;
                VkClearRect split_rects[2] = {r0, r0};
                split_rects[0].rect.extent.height = h_top;
                split_rects[1].rect.offset.y = r0.rect.offset.y + static_cast<int32_t>(h_top);
                split_rects[1].rect.extent.height = h_bot;
                g_vk_multi_rect_clears.fetch_add(1ULL, std::memory_order_relaxed);
                b.vk.pfn_vkCmdClearAttachments(cmd, p->att_cnt, p->atts, 2u, split_rects);
            } else {
                b.vk.pfn_vkCmdClearAttachments(cmd, p->att_cnt, p->atts, rcnt, p->rects);
            }
        }
        break;
    }
    case ENC_OP_DRAW: {
        if (b.bench_cpu_only) {
            break;
        }
        const auto *p = reinterpret_cast<const EncDrawPayload *>(payload);
        const uint32_t fi = (p->frame_idx < DW8_VK_MAX_FRAMES_IN_FLIGHT) ? p->frame_idx : 0u;
        EncCmdStateCache &cs = g_enc_cmd_cache[fi];
        const bool first = !cs.valid;
        VkCommandBuffer cmd = b.frames[p->frame_idx].cmd;
        VkPipeline pipe = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(p->pipe_u64));
        if (first || cs.pipe_u64 != p->pipe_u64) {
            b.vk.pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            cs.pipe_u64 = p->pipe_u64;
        }
        if (first || std::memcmp(&cs.vp, &p->vp, sizeof(VkViewport)) != 0) {
            b.vk.pfn_vkCmdSetViewport(cmd, 0, 1, &p->vp);
            cs.vp = p->vp;
        }
        if (first || std::memcmp(&cs.scissor, &p->scissor, sizeof(VkRect2D)) != 0) {
            b.vk.pfn_vkCmdSetScissor(cmd, 0, 1, &p->scissor);
            cs.scissor = p->scissor;
        }
        if (b.vk.pfn_vkCmdSetDepthBias &&
            (first || cs.db_const != p->depth_bias_const || cs.db_clamp != p->depth_bias_clamp || cs.db_slope != p->depth_bias_slope)) {
            b.vk.pfn_vkCmdSetDepthBias(cmd, p->depth_bias_const, p->depth_bias_clamp, p->depth_bias_slope);
            cs.db_const = p->depth_bias_const;
            cs.db_clamp = p->depth_bias_clamp;
            cs.db_slope = p->depth_bias_slope;
        }
        if (b.vk.pfn_vkCmdSetStencilReference && (first || cs.stencil_ref != p->stencil_ref)) {
            b.vk.pfn_vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, p->stencil_ref);
            cs.stencil_ref = p->stencil_ref;
        }
        if (b.vk.pfn_vkCmdSetBlendConstants &&
            (first || std::memcmp(cs.blend_consts, p->blend_consts, sizeof(cs.blend_consts)) != 0)) {
            b.vk.pfn_vkCmdSetBlendConstants(cmd, p->blend_consts);
            std::memcpy(cs.blend_consts, p->blend_consts, sizeof(cs.blend_consts));
        }
        if (b.vk.pfn_vkCmdSetStencilCompareMask && (first || cs.stencil_cmp_mask != p->stencil_compare_mask)) {
            b.vk.pfn_vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, p->stencil_compare_mask);
            cs.stencil_cmp_mask = p->stencil_compare_mask;
        }
        if (b.vk.pfn_vkCmdSetStencilWriteMask && (first || cs.stencil_wr_mask != p->stencil_write_mask)) {
            b.vk.pfn_vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, p->stencil_write_mask);
            cs.stencil_wr_mask = p->stencil_write_mask;
        }
        cs.valid = true;
        b.vk.pfn_vkCmdPushConstants(cmd, b.pipeline_layout,
                                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                    0, sizeof(dw8_vk_push_constants_t), &p->pc);
        if (p->dummy_vb_u64 != 0 && (first || cs.dummy_vb_u64 != p->dummy_vb_u64)) {
            VkBuffer dvb = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(p->dummy_vb_u64));
            VkDeviceSize zero = 0;
            b.vk.pfn_vkCmdBindVertexBuffers(cmd, 4, 1, &dvb, &zero);
            cs.dummy_vb_u64 = p->dummy_vb_u64;
        }
        if (first ||
            cs.sets_u64[0] != p->sets_u64[0] ||
            cs.sets_u64[1] != p->sets_u64[1] ||
            cs.sets_u64[2] != p->sets_u64[2] ||
            cs.dyn_offs[0] != p->dyn_offs[0] ||
            cs.dyn_offs[1] != p->dyn_offs[1]) {
            VkDescriptorSet sets[3] = {
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(p->sets_u64[0])),
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(p->sets_u64[1])),
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(p->sets_u64[2])),
            };
            b.vk.pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                            b.pipeline_layout, 0, 3, sets, 2, p->dyn_offs);
            cs.sets_u64[0] = p->sets_u64[0];
            cs.sets_u64[1] = p->sets_u64[1];
            cs.sets_u64[2] = p->sets_u64[2];
            cs.dyn_offs[0] = p->dyn_offs[0];
            cs.dyn_offs[1] = p->dyn_offs[1];
        }
        for (uint32_t st = 0; st < 4u; ++st) {
            if (((p->vb_mask >> st) & 1u) && p->vb_u64[st] != 0) {
                VkBuffer vb = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(p->vb_u64[st]));
                VkDeviceSize vo = p->vb_off[st];
                b.vk.pfn_vkCmdBindVertexBuffers(cmd, st, 1, &vb, &vo);
            }
        }
        const uint32_t inst_cnt = p->_vb_pad ? p->_vb_pad : 1u;
        if (p->is_indexed) {
            if (p->ib_u64 != 0) {
                VkBuffer ib = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(p->ib_u64));
                b.vk.pfn_vkCmdBindIndexBuffer(cmd, ib, p->ib_off, static_cast<VkIndexType>(p->itype));
            }
            b.vk.pfn_vkCmdDrawIndexed(cmd, p->vcnt, inst_cnt, p->first_i, p->base_v, 0);
        } else {
            b.vk.pfn_vkCmdDraw(cmd, p->vcnt, inst_cnt, p->first_v, 0);
        }
        break;
    }
    case ENC_OP_COPY_IMG_TO_BUF: {
        const auto *p = reinterpret_cast<const EncCopyImgToBufPayload *>(payload);
        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageExtent = {p->w, p->h, 1};
        b.vk.pfn_vkCmdCopyImageToBuffer(
            b.frames[p->frame_idx].cmd,
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(p->img_u64)),
            static_cast<VkImageLayout>(p->img_layout),
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(p->buf_u64)),
            1, &bic);
        break;
    }
    case ENC_OP_SUBMIT_PRESENT: {
        const auto *p = reinterpret_cast<const EncSubmitPresentPayload *>(payload);
        VkCommandBuffer cmd = b.frames[p->frame_idx].cmd;
        b.vk.pfn_vkEndCommandBuffer(cmd);
        VkFence fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(p->in_flight_u64));
        b.vk.pfn_vkResetFences(b.device, 1, &fence);

        VkSemaphoreSubmitInfo wait_infos[2]{};
        uint32_t wait_cnt = 0;
        if (p->has_swap && p->img_avail_u64 != 0) {
            wait_infos[wait_cnt].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait_infos[wait_cnt].semaphore = reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(p->img_avail_u64));
            wait_infos[wait_cnt].stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            wait_cnt++;
        }
        if (p->dma_sem_u64 != 0 && p->dma_wait_val > 0) {
            wait_infos[wait_cnt].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait_infos[wait_cnt].semaphore = reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(p->dma_sem_u64));
            wait_infos[wait_cnt].value = p->dma_wait_val;
            wait_infos[wait_cnt].stageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            wait_cnt++;
        }
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbsi.commandBuffer = cmd;
        VkSemaphoreSubmitInfo sig_si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig_si.semaphore = reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(p->render_done_u64));
        sig_si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si2.waitSemaphoreInfoCount = wait_cnt;
        si2.pWaitSemaphoreInfos = wait_cnt ? wait_infos : nullptr;
        si2.commandBufferInfoCount = 1;
        si2.pCommandBufferInfos = &cbsi;
        si2.signalSemaphoreInfoCount = (p->has_swap && p->render_done_u64 != 0) ? 1u : 0u;
        si2.pSignalSemaphoreInfos = &sig_si;
        VkResult sr = b.vk.pfn_vkQueueSubmit2(b.gfx_queue, 1, &si2, fence);
        b.enc_last_submit_rc.store(static_cast<int>(sr), std::memory_order_release);
        b.enc_done_seq.store(p->seq, std::memory_order_release);
        b.enc_done_cv.notify_all();
        break;
    }
    case ENC_OP_FLUSH: {
        const auto *p = reinterpret_cast<const EncFlushPayload *>(payload);
        b.enc_done_seq.store(p->seq, std::memory_order_release);
        b.enc_done_cv.notify_all();
        break;
    }
    default:
        break;
    }
}

void enc_push_and_wake(AdrenoBackend &b, uint16_t op, const void *payload, uint16_t bytes) {
    if (!b.enc_running.load(std::memory_order_acquire)) {
        if (op != ENC_OP_SHUTDOWN && payload != nullptr) {
            if (op == ENC_OP_DRAW) {
                const auto *dp = static_cast<const EncDrawPayload *>(payload);
                const uint32_t fi = (dp->frame_idx < DW8_VK_MAX_FRAMES_IN_FLIGHT) ? dp->frame_idx : 0u;
                g_enc_cmd_cache[fi].valid = false;
            }
            enc_execute_packet(b, op, static_cast<const uint8_t *>(payload));
        }
        return;
    }
    auto t0 = std::chrono::steady_clock::now();
    while (!b.enc_ring.push_packet(op, payload, bytes)) {
        b.enc_wake_cv.notify_one();
        if (!b.enc_running.load(std::memory_order_acquire)) return;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) return;
        std::this_thread::yield();
    }
    b.enc_wake_cv.notify_one();
}

void flush_enc_worker(AdrenoBackend &b) {
    if (!b.enc_running.load(std::memory_order_acquire)) return;
    uint64_t seq = b.enc_pushed_seq.fetch_add(1, std::memory_order_relaxed) + 1ULL;
    EncFlushPayload fp{seq};
    enc_push_and_wake(b, ENC_OP_FLUSH, &fp, sizeof(fp));
    std::unique_lock<std::mutex> lk(b.enc_wake_mtx);
    b.enc_done_cv.wait_for(lk, std::chrono::seconds(2), [&]() {
        return b.enc_done_seq.load(std::memory_order_acquire) >= seq ||
               !b.enc_running.load(std::memory_order_acquire);
    });
}

static void *enc_worker_entry(void *arg) {
    AdrenoBackend &b = *static_cast<AdrenoBackend *>(arg);
#if defined(__linux__) || defined(__ANDROID__)
    pthread_setname_np(pthread_self(), "DW8_VkEnc");
#endif
    if (dw8_sched_register_vk_enc_thread) dw8_sched_register_vk_enc_thread();
    else if (dw8_sched_pin_vk_enc_thread) dw8_sched_pin_vk_enc_thread();

    alignas(16) uint8_t pkt_buf[kEncMaxPacketBytes];
    for (;;) {
        if (dw8_watchdog_heartbeat) dw8_watchdog_heartbeat(2); /* 2 = VK_ENC */
        uint16_t op = ENC_OP_NOP;
        uint16_t sz = 0;
        while (b.enc_ring.pop_packet(op, pkt_buf, sz, sizeof(pkt_buf))) {
            if (op == ENC_OP_SHUTDOWN) return nullptr;
            enc_execute_packet(b, op, pkt_buf);
            if (dw8_watchdog_heartbeat) dw8_watchdog_heartbeat(2);
        }
        if (!b.enc_running.load(std::memory_order_acquire)) return nullptr;
        std::unique_lock<std::mutex> lk(b.enc_wake_mtx);
        b.enc_wake_cv.wait_for(lk, std::chrono::milliseconds(2), [&]() {
            return !b.enc_running.load(std::memory_order_acquire) ||
                   b.enc_ring.write_pos.load(std::memory_order_acquire) !=
                       b.enc_ring.read_pos.load(std::memory_order_acquire);
        });
    }
}

void start_enc_worker(AdrenoBackend &b) {
    if (!env_truthy("DW8_VK_ENABLE_ASYNC_ENC")) return;
    if (b.enc_running.load(std::memory_order_acquire) || b.enc_thread_started) return;
    b.enc_running.store(1, std::memory_order_release);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (pthread_create(&b.enc_thread, &attr, enc_worker_entry, &b) == 0) {
        b.enc_thread_started = 1;
    } else {
        b.enc_running.store(0, std::memory_order_release);
    }
    pthread_attr_destroy(&attr);
}

void stop_enc_worker(AdrenoBackend &b) {
    if (!b.enc_running.load(std::memory_order_acquire) && !b.enc_thread_started) return;
    b.enc_running.store(0, std::memory_order_release);
    b.enc_ring.push_packet(ENC_OP_SHUTDOWN, nullptr, 0);
    b.enc_wake_cv.notify_all();
    if (b.enc_thread_started) {
        pthread_join(b.enc_thread, nullptr);
        b.enc_thread_started = 0;
    }
}

void destroy_texture_obj(AdrenoBackend &b, TextureObj &t) {
    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        b.frames[fi].cached_set0 = VK_NULL_HANDLE;
        b.frames[fi].cached_set1 = VK_NULL_HANDLE;
        b.frames[fi].cached_set2 = VK_NULL_HANDLE;
    }
    if (t.depth_copy_view != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.depth_copy_view, nullptr);
        t.depth_copy_view = VK_NULL_HANDLE;
    }
    if (t.depth_copy_img != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImage) {
        b.vk.pfn_vkDestroyImage(b.device, t.depth_copy_img, nullptr);
        t.depth_copy_img = VK_NULL_HANDLE;
    }
    if (t.depth_copy_mem != VK_NULL_HANDLE && b.vk.pfn_vkFreeMemory) {
        b.vk.pfn_vkFreeMemory(b.device, t.depth_copy_mem, nullptr);
        t.depth_copy_mem = VK_NULL_HANDLE;
    }
    t.depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t.depth_copy_w = 0u;
    t.depth_copy_h = 0u;
    t.depth_copy_dirty = 1;
    if (t.color_copy_view_srgb != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.color_copy_view_srgb, nullptr);
        t.color_copy_view_srgb = VK_NULL_HANDLE;
    }
    if (t.color_copy_view != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.color_copy_view, nullptr);
        t.color_copy_view = VK_NULL_HANDLE;
    }
    if (t.color_copy_img != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImage) {
        b.vk.pfn_vkDestroyImage(b.device, t.color_copy_img, nullptr);
        t.color_copy_img = VK_NULL_HANDLE;
    }
    if (t.color_copy_mem != VK_NULL_HANDLE && b.vk.pfn_vkFreeMemory) {
        b.vk.pfn_vkFreeMemory(b.device, t.color_copy_mem, nullptr);
        t.color_copy_mem = VK_NULL_HANDLE;
    }
    t.color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t.color_copy_w = 0u;
    t.color_copy_h = 0u;
    t.color_dirty_x0 = 0;
    t.color_dirty_y0 = 0;
    t.color_dirty_x1 = 0;
    t.color_dirty_y1 = 0;
    t.color_copy_dirty = 1;
    for (uint32_t fi = 0; fi < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++fi) {
        if (t.rb_ptr[fi] != nullptr && t.rb_mem[fi] != VK_NULL_HANDLE && b.vk.pfn_vkUnmapMemory) {
            b.vk.pfn_vkUnmapMemory(b.device, t.rb_mem[fi]);
        }
        t.rb_ptr[fi] = nullptr;
        if (t.rb_buf[fi] != VK_NULL_HANDLE && b.vk.pfn_vkDestroyBuffer) {
            b.vk.pfn_vkDestroyBuffer(b.device, t.rb_buf[fi], nullptr);
            t.rb_buf[fi] = VK_NULL_HANDLE;
        }
        if (t.rb_mem[fi] != VK_NULL_HANDLE && b.vk.pfn_vkFreeMemory) {
            b.vk.pfn_vkFreeMemory(b.device, t.rb_mem[fi], nullptr);
            t.rb_mem[fi] = VK_NULL_HANDLE;
        }
        t.rb_slot_valid[fi] = 0u;
    }
    t.rb_cap = 0u;
    t.rb_auto_stage = 0u;
    t.rb_dirty_in_open_cmd = 0u;
    t.rb_latest_submitted_slot = -1;
    t.rb_latest_completed_slot = -1;
    if (t.sample_view != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.sample_view, nullptr);
        t.sample_view = VK_NULL_HANDLE;
    }
    if (t.view_srgb != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.view_srgb, nullptr);
        t.view_srgb = VK_NULL_HANDLE;
    }
    if (t.view != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
        b.vk.pfn_vkDestroyImageView(b.device, t.view, nullptr);
        t.view = VK_NULL_HANDLE;
    }
    if (t.image != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImage) {
        b.vk.pfn_vkDestroyImage(b.device, t.image, nullptr);
        t.image = VK_NULL_HANDLE;
    }
    if (t.mem != VK_NULL_HANDLE && b.vk.pfn_vkFreeMemory) {
        b.vk.pfn_vkFreeMemory(b.device, t.mem, nullptr);
        t.mem = VK_NULL_HANDLE;
    }
}

void flush_deferred_destroys(AdrenoBackend &b, FrameSync &fs) {
    if (!fs.retired_cmds.empty() && fs.cmd_pool != VK_NULL_HANDLE && b.vk.pfn_vkFreeCommandBuffers) {
        b.vk.pfn_vkFreeCommandBuffers(b.device, fs.cmd_pool,
                                      static_cast<uint32_t>(fs.retired_cmds.size()),
                                      fs.retired_cmds.data());
    }
    fs.retired_cmds.clear();
    for (VkImageView iv : fs.deferred_views) {
        if (iv != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImageView) {
            b.vk.pfn_vkDestroyImageView(b.device, iv, nullptr);
        }
    }
    fs.deferred_views.clear();
    for (VkImage img : fs.deferred_images) {
        if (img != VK_NULL_HANDLE && b.vk.pfn_vkDestroyImage) {
            b.vk.pfn_vkDestroyImage(b.device, img, nullptr);
        }
    }
    fs.deferred_images.clear();
    for (VkBuffer buf : fs.deferred_buffers) {
        if (buf != VK_NULL_HANDLE && b.vk.pfn_vkDestroyBuffer) {
            b.vk.pfn_vkDestroyBuffer(b.device, buf, nullptr);
        }
    }
    fs.deferred_buffers.clear();
    for (VkShaderModule sm : fs.deferred_shaders) {
        if (sm != VK_NULL_HANDLE && b.vk.pfn_vkDestroyShaderModule) {
            b.vk.pfn_vkDestroyShaderModule(b.device, sm, nullptr);
        }
    }
    fs.deferred_shaders.clear();
    for (VkDeviceMemory mem : fs.deferred_mems) {
        if (mem != VK_NULL_HANDLE && b.vk.pfn_vkFreeMemory) {
            b.vk.pfn_vkFreeMemory(b.device, mem, nullptr);
        }
    }
    fs.deferred_mems.clear();
}

void init_default_d3d9_states(AdrenoBackend &b) {
    std::memset(b.render_states, 0, sizeof(b.render_states));
    b.render_states[7]   = 1u;          /* D3DRS_ZENABLE = TRUE */
    b.render_states[8]   = 3u;          /* D3DRS_FILLMODE = SOLID */
    b.render_states[14]  = 1u;          /* D3DRS_ZWRITEENABLE = TRUE */
    b.render_states[15]  = 0u;          /* D3DRS_ALPHATESTENABLE = FALSE */
    b.render_states[19]  = 2u;          /* D3DRS_SRCBLEND = ONE */
    b.render_states[20]  = 1u;          /* D3DRS_DESTBLEND = ZERO */
    b.render_states[22]  = 3u;          /* D3DRS_CULLMODE = CCW */
    b.render_states[23]  = 4u;          /* D3DRS_ZFUNC = LESSEQUAL */
    b.render_states[24]  = 0u;          /* D3DRS_ALPHAREF = 0 */
    b.render_states[25]  = 8u;          /* D3DRS_ALPHAFUNC = ALWAYS */
    b.render_states[27]  = 0u;          /* D3DRS_ALPHABLENDENABLE = FALSE */
    b.render_states[52]  = 0u;          /* D3DRS_STENCILENABLE = FALSE */
    b.render_states[53]  = 1u;          /* D3DRS_STENCILFAIL = KEEP */
    b.render_states[54]  = 1u;          /* D3DRS_STENCILZFAIL = KEEP */
    b.render_states[55]  = 1u;          /* D3DRS_STENCILPASS = KEEP */
    b.render_states[56]  = 8u;          /* D3DRS_STENCILFUNC = ALWAYS */
    b.render_states[57]  = 0u;          /* D3DRS_STENCILREF = 0 */
    b.render_states[58]  = 0xFFFFFFFFu; /* D3DRS_STENCILMASK */
    b.render_states[59]  = 0xFFFFFFFFu; /* D3DRS_STENCILWRITEMASK */
    b.render_states[154] = 0x3F800000u; /* D3DRS_POINTSIZE = 1.0f */
    b.render_states[166] = 0x42800000u; /* D3DRS_POINTSIZE_MAX = 64.0f */
    b.render_states[168] = 0xFu;        /* D3DRS_COLORWRITEENABLE = RGBA */
    b.render_states[171] = 1u;          /* D3DRS_BLENDOP = ADD */
    b.render_states[185] = 0u;          /* D3DRS_TWOSIDEDSTENCILMODE = FALSE */
    b.render_states[186] = 1u;          /* D3DRS_CCW_STENCILFAIL = KEEP */
    b.render_states[187] = 1u;          /* D3DRS_CCW_STENCILZFAIL = KEEP */
    b.render_states[188] = 1u;          /* D3DRS_CCW_STENCILPASS = KEEP */
    b.render_states[189] = 8u;          /* D3DRS_CCW_STENCILFUNC = ALWAYS */
    b.render_states[190] = 0xFu;        /* D3DRS_COLORWRITEENABLE1 = RGBA */
    b.render_states[191] = 0xFu;        /* D3DRS_COLORWRITEENABLE2 = RGBA */
    b.render_states[192] = 0xFu;        /* D3DRS_COLORWRITEENABLE3 = RGBA */
    b.render_states[193] = 0xFFFFFFFFu; /* D3DRS_BLENDFACTOR */
    b.render_states[206] = 0u;          /* D3DRS_SEPARATEALPHABLENDENABLE = FALSE */
    b.render_states[207] = 2u;          /* D3DRS_SRCBLENDALPHA = ONE */
    b.render_states[208] = 1u;          /* D3DRS_DESTBLENDALPHA = ZERO */
    b.render_states[209] = 1u;          /* D3DRS_BLENDOPALPHA = ADD */

    std::memset(b.tss_states, 0, sizeof(b.tss_states));
    b.tss_states[0][1] = 4u;            /* COLOROP = MODULATE */
    b.tss_states[0][2] = 2u;            /* COLORARG1 = TEXTURE */
    b.tss_states[0][3] = 0u;            /* COLORARG2 = DIFFUSE */
    b.tss_states[0][4] = 2u;            /* ALPHAOP = SELECTARG1 */
    b.tss_states[0][5] = 2u;            /* ALPHAARG1 = TEXTURE */
    b.tss_states[0][6] = 0u;            /* ALPHAARG2 = DIFFUSE */

    std::memset(b.sampler_states, 0, sizeof(b.sampler_states));
    for (uint32_t s = 0; s < kMaxSamplers; ++s) {
        b.sampler_states[s][1] = 1u;    /* ADDRESSU = WRAP */
        b.sampler_states[s][2] = 1u;    /* ADDRESSV = WRAP */
        b.sampler_states[s][3] = 1u;    /* ADDRESSW = WRAP */
        b.sampler_states[s][5] = 1u;    /* MAGFILTER = POINT */
        b.sampler_states[s][6] = 1u;    /* MINFILTER = POINT */
        b.sampler_states[s][7] = 0u;    /* MIPFILTER = NONE */
    }
    std::memset(b.dmap_sampler_states, 0, sizeof(b.dmap_sampler_states));
    b.dmap_sampler_states[1] = 1u;
    b.dmap_sampler_states[2] = 1u;
    b.dmap_sampler_states[3] = 1u;
    b.dmap_sampler_states[5] = 1u;
    b.dmap_sampler_states[6] = 1u;
    b.push_consts.ps_alpha_ref = 0.0f;
    b.push_consts.vs_point_size = 1.0f;
    b.push_consts.vs_point_max = 64.0f;
}

void reset_gamma_ramp_identity(AdrenoBackend &b) {
    for (uint32_t ch = 0; ch < 3u; ++ch) {
        for (uint32_t i = 0; i < 256u; ++i) {
            b.gamma_ramp[ch][i] = static_cast<uint16_t>(i * 257u);
        }
    }
    b.gamma_is_identity = 1;
    b.gamma_lut_dirty = 1;
}

bool is_depth_texture_format(uint32_t d3d_fmt) {
    const dw8_d3d9_fmt_info_t *info = dw8_d3d9_fmt_lookup(d3d_fmt);
    return info != nullptr && info->is_depth_sampled != 0u;
}

bool is_transient_depth_ds(const AdrenoBackend &b, const TextureObj *ds) {
    if (!ds) return false;
    /* On Adreno TBDR, STORE_OP_DONT_CARE discards depth/stencil in GMEM across split render passes.
     * Keep STORE_OP_STORE by default unless explicitly opted in via DW8_VK_ALLOW_TRANSIENT_DEPTH=1. */
    if (!env_truthy("DW8_VK_ALLOW_TRANSIENT_DEPTH")) return false;
    if (env_truthy("DW8_VK_FORCE_DEPTH_STORE")) return false;
    if (ds == &b.scene_depth) return true;
    if (!ds->is_depth) return false;
    if (ds->is_depth_sampled) return false;
    if (is_depth_texture_format(ds->d3d_fmt)) return false;
    return true;
}

void compute_promoted_rt_dims(const AdrenoBackend &b, uint32_t orig_w, uint32_t orig_h,
                              int is_rt, int is_depth, uint32_t &out_w, uint32_t &out_h,
                              bool &out_is_promoted_rt, bool &out_is_promoted_shadow) {
    out_w = orig_w;
    out_h = orig_h;
    out_is_promoted_rt = false;
    out_is_promoted_shadow = false;
    if (!is_rt && !is_depth) return;

    /* Promote ONLY fullscreen 1:1 RTs/DS by default so sub-res Bloom/DOF blur pyramids
     * (including 1px-padded pairs like 482x302/242x152/240x150) and 1024x2048 shadow maps
     * keep exact shader texel_size ratios. Opt-in overrides:
     *   DW8_VK_PROMOTE_SUBRES_POST=1, DW8_VK_PROMOTE_SHADOW=1 */
    if (orig_w != orig_h && env_truthy("DW8_VK_PROMOTE_FULLSCREEN_RT")) {
        const bool match_bb_full = (b.guest_bb_w >= 640u && b.guest_bb_h >= 360u &&
                                    orig_w == b.guest_bb_w && orig_h == b.guest_bb_h);
        if (match_bb_full ||
            (orig_w == 1920u && orig_h == 1200u) ||
            (orig_w == 1920u && orig_h == 1080u)) {
            out_w = std::max(1u, b.scene_width);
            out_h = std::max(1u, b.scene_height);
            out_is_promoted_rt = true;
            return;
        }
        if (env_truthy("DW8_VK_PROMOTE_SUBRES_POST")) {
            const bool match_bb_half = (b.guest_bb_w >= 640u && b.guest_bb_h >= 360u &&
                                        orig_w * 2u == b.guest_bb_w && orig_h * 2u == b.guest_bb_h);
            const bool match_bb_qtr  = (b.guest_bb_w >= 640u && b.guest_bb_h >= 360u &&
                                        orig_w * 4u == b.guest_bb_w && orig_h * 4u == b.guest_bb_h);
            if (match_bb_half ||
                (orig_w == 960u && orig_h == 600u) ||
                (orig_w == 960u && orig_h == 540u)) {
                out_w = std::max(1u, b.scene_width / 2u);
                out_h = std::max(1u, b.scene_height / 2u);
                out_is_promoted_rt = true;
                return;
            }
            if (match_bb_qtr ||
                (orig_w == 480u && orig_h == 300u) ||
                (orig_w == 480u && orig_h == 270u)) {
                out_w = std::max(1u, b.scene_width / 4u);
                out_h = std::max(1u, b.scene_height / 4u);
                out_is_promoted_rt = true;
                return;
            }
        }
    }

    /* Square Cascade Shadow Map 2x promotion (opt-in via DW8_VK_PROMOTE_SHADOW=1) */
    if (orig_w == orig_h && (orig_w == 1024u || orig_w == 2048u) &&
        env_truthy("DW8_VK_PROMOTE_SHADOW") &&
        !env_truthy("DW8_FORCE_ORIG") && !env_truthy("DW8_VK_DISABLE_HIRES_SHADOW")) {
        const uint32_t max_dim = b.phys_props.limits.maxImageDimension2D ? b.phys_props.limits.maxImageDimension2D : 4096u;
        if (orig_w * 2u <= max_dim) {
            out_w = orig_w * 2u;
            out_h = orig_h * 2u;
            out_is_promoted_shadow = true;
        }
    }
}

void recreate_promoted_offscreen_textures(AdrenoBackend &b) {
    if (b.device == VK_NULL_HANDLE) return;
    for (auto &kv : b.textures) {
        TextureObj &tex = kv.second;
        if ((!tex.is_rt && !tex.is_depth) || !tex.is_promoted_rt || tex.is_cube || tex.is_3d) continue;
        const uint32_t ow = tex.orig_w ? tex.orig_w : tex.guest_w;
        const uint32_t oh = tex.orig_h ? tex.orig_h : tex.guest_h;
        if (ow == 0 || oh == 0) continue;
        uint32_t new_w = ow, new_h = oh;
        bool prom_rt = false, prom_sh = false;
        compute_promoted_rt_dims(b, ow, oh, tex.is_rt, tex.is_depth, new_w, new_h, prom_rt, prom_sh);
        if (new_w == tex.width && new_h == tex.height && tex.image != VK_NULL_HANDLE) continue;
        destroy_texture_obj(b, tex);
        VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (tex.is_depth) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        else if (tex.is_rt) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageCreateFlags cflags = (!tex.is_depth && tex.vk_fmt == VK_FORMAT_B8G8R8A8_UNORM) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
        VkImageAspectFlags asp = tex.is_depth ? vk_depth_aspect_for_format(tex.vk_fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
        reset_depth_copy_meta(tex);
        allocate_image_with_tile_fallback(tex, cflags, u, new_w, new_h, tex.vk_fmt, asp);
        tex.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
}

void compute_drs_dims(int level, uint32_t out_w, uint32_t out_h, uint32_t &out_sw, uint32_t &out_sh) {
    /* Exact 5-level even-aligned table for base 3040x1904:
     *   0: 3040x1904 (1.00x), 1: 2584x1618 (0.85x), 2: 2280x1428 (0.75x),
     *   3: 2028x1270 (0.67x), 4: 1520x952  (0.50x). */
    const int lv = (level < 0) ? 0 : ((level > 4) ? 4 : level);
    if (out_w == DW8_VK_NATIVE_WIDTH && out_h == DW8_VK_NATIVE_HEIGHT) {
        static constexpr uint32_t kW[5] = {3040u, 2584u, 2280u, 2028u, 1520u};
        static constexpr uint32_t kH[5] = {1904u, 1618u, 1428u, 1270u, 952u};
        out_sw = kW[lv];
        out_sh = kH[lv];
        return;
    }
    static constexpr float kScale[5] = {1.00f, 0.85f, 0.75f, 2.0f / 3.0f, 0.50f};
    uint32_t sw = static_cast<uint32_t>(std::lround(static_cast<double>(out_w) * kScale[lv]));
    uint32_t sh = static_cast<uint32_t>(std::lround(static_cast<double>(out_h) * kScale[lv]));
    sw = std::max(2u, (sw + 1u) & ~1u);
    sh = std::max(2u, (sh + 1u) & ~1u);
    out_sw = std::min(sw, std::max(2u, out_w));
    out_sh = std::min(sh, std::max(2u, out_h));
}

void reset_depth_copy_meta(TextureObj &t) {
    t.depth_copy_w = 0u;
    t.depth_copy_h = 0u;
    t.depth_copy_dirty = 1u;
    t.depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t.color_copy_w = 0u;
    t.color_copy_h = 0u;
    t.color_dirty_x0 = 0;
    t.color_dirty_y0 = 0;
    t.color_dirty_x1 = 0;
    t.color_dirty_y1 = 0;
    t.color_copy_dirty = 1u;
    t.color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

void invalidate_all_cached_descriptors(AdrenoBackend &b) {
    /* Reset ALL per-frame descriptor pools & cached UBO bindings after vkDeviceWaitIdle
     * so no descriptor set can ever reference a destroyed scene_rt / scene_depth / depth_copy_view. */
    for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
        FrameSync &fs = b.frames[i];
        if (fs.desc_pool != VK_NULL_HANDLE && b.vk.pfn_vkResetDescriptorPool) {
            b.vk.pfn_vkResetDescriptorPool(b.device, fs.desc_pool, 0);
        }
        for (VkDescriptorPool odp : fs.overflow_desc_pools) {
            if (odp != VK_NULL_HANDLE && b.vk.pfn_vkResetDescriptorPool) {
                b.vk.pfn_vkResetDescriptorPool(b.device, odp, 0);
            }
        }
        fs.cur_vs_ubo_buf = VK_NULL_HANDLE;
        fs.cur_vs_ubo_off = 0u;
        fs.cur_ps_ubo_buf = VK_NULL_HANDLE;
        fs.cur_ps_ubo_off = 0u;
        fs.ubo_frame_id = UINT64_MAX;
    }
    reset_depth_copy_meta(b.scene_depth);
    reset_depth_copy_meta(b.scene_rt);
    reset_depth_copy_meta(b.composite_rt);
    for (auto &kv : b.textures) {
        if ((kv.second.is_depth || kv.second.is_rt) && kv.second.is_promoted_rt) {
            reset_depth_copy_meta(kv.second);
        }
    }
}

void emit_breadcrumb_fill(AdrenoBackend &b, VkCommandBuffer cmd, uint32_t slot_idx,
                          uint32_t frame_stage, uint32_t pass_rt_mask,
                          uint32_t vs_hash32, uint32_t ps_or_draws) {
    if (b.breadcrumb_mode <= 0 || b.breadcrumb_buf == VK_NULL_HANDLE || !b.vk.pfn_vkCmdFillBuffer) return;
    const uint32_t idx = slot_idx & (kVkBreadcrumbSlots - 1u);
    const VkDeviceSize base = static_cast<VkDeviceSize>(idx) * sizeof(VkBreadcrumbSlot);
    /* Pure Vulkan 1.0 pass-boundary write (strictly outside Render Pass, zero VK_AMD_*, zero global barrier) */
    b.vk.pfn_vkCmdFillBuffer(cmd, b.breadcrumb_buf, base + 0u,  4u, frame_stage);
    b.vk.pfn_vkCmdFillBuffer(cmd, b.breadcrumb_buf, base + 4u,  4u, pass_rt_mask);
    b.vk.pfn_vkCmdFillBuffer(cmd, b.breadcrumb_buf, base + 8u,  4u, vs_hash32);
    b.vk.pfn_vkCmdFillBuffer(cmd, b.breadcrumb_buf, base + 12u, 4u, ps_or_draws);
}

void dump_device_fault_and_breadcrumbs(AdrenoBackend &b, const char *reason) {
    std::fprintf(stderr, "[vk_adreno][FAULT] reason=%s bcr_mode=%d cursor=%u\n",
                 reason ? reason : "unknown",
                 b.breadcrumb_mode,
                 b.breadcrumb_cursor.load(std::memory_order_relaxed));
    if (b.breadcrumb_ptr) {
        const uint32_t cur = b.breadcrumb_cursor.load(std::memory_order_relaxed);
        const uint32_t start = (cur >= 8u) ? (cur - 8u) : 0u;
        for (uint32_t i = start; i < cur; ++i) {
            const VkBreadcrumbSlot &sl = b.breadcrumb_ptr[i & (kVkBreadcrumbSlots - 1u)];
            std::fprintf(stderr,
                         "[vk_adreno][BCR] idx=%u frame_stage=0x%08x rt_mask=0x%08x vs=0x%08x ps_or_draws=0x%08x\n",
                         i & (kVkBreadcrumbSlots - 1u),
                         sl.frame_stage, sl.pass_rt_mask, sl.last_vs_hash32, sl.last_ps_hash32_or_draws);
        }
    }
    if (b.breadcrumb_mode >= 2) {
        const uint32_t head = b.cpu_draw_ring_head.load(std::memory_order_relaxed);
        const uint32_t cnt = std::min<uint32_t>(head, 8u);
        for (uint32_t k = 0; k < cnt; ++k) {
            const auto &e = b.cpu_draw_ring[(head - cnt + k) & (kVkCpuDrawRingCap - 1u)];
            std::fprintf(stderr,
                         "[vk_adreno][DRAW_RING] draw=%u frame=%u vs=0x%08x ps=0x%08x\n",
                         e.draw_idx, e.frame, e.vs_hash32, e.ps_hash32);
        }
    }
    if (b.has_device_fault && b.device != VK_NULL_HANDLE && b.vk.pfn_vkGetDeviceFaultInfoEXT) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (b.vk.pfn_vkGetDeviceFaultInfoEXT(b.device, &counts, nullptr) == VK_SUCCESS) {
            std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
            info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
            if (b.vk.pfn_vkGetDeviceFaultInfoEXT(b.device, &counts, &info) == VK_SUCCESS) {
                std::fprintf(stderr, "[vk_adreno][DEVICE_FAULT] desc=\"%s\" addrs=%u vendors=%u\n",
                             info.description, counts.addressInfoCount, counts.vendorInfoCount);
                for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
                    std::fprintf(stderr, "[vk_adreno][DEVICE_FAULT][ADDR] type=%d addr=0x%llx prec=0x%llx\n",
                                 addrs[i].addressType,
                                 static_cast<unsigned long long>(addrs[i].reportedAddress),
                                 static_cast<unsigned long long>(addrs[i].addressPrecision));
                }
            }
        }
    }
}

void apply_drs_resize_now(AdrenoBackend &b, int target_level, int want_drs, bool force_recreate_rt) {
    const int lv = (target_level < 0) ? 0 : ((target_level > 4) ? 4 : target_level);
    b.drs_level = lv;
    b.telemetry.drs_active = want_drs ? 1 : 0;
    b.telemetry.sgsr2_active = 0; /* Phase A hard invariant: legacy SGSR2 permanently disabled */
    compute_drs_dims(want_drs ? lv : 0, b.out_width, b.out_height, b.scene_width, b.scene_height);
    b.telemetry.scene_width = b.scene_width;
    b.telemetry.scene_height = b.scene_height;
    b.drs_last_switch_frame = b.monotonic_frame_counter;
    if (dw8_crash_record_gfx_op) {
        dw8_crash_record_gfx_op(0x44525331u /* "DRS1" */, static_cast<uint32_t>(lv),
                                (b.scene_width << 16) | (b.scene_height & 0xFFFFu));
    }
    if (b.device == VK_NULL_HANDLE) return;

    if (dw8_watchdog_set_exempt) dw8_watchdog_set_exempt(DW8_WD_EXEMPT_DRS_RESIZE, 1);
    end_rendering_if_active(b);
    flush_enc_worker(b);
    if (b.recording_frame) {
        b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
        b.recording_frame = 0;
    }
    b.vk.pfn_vkDeviceWaitIdle(b.device);
    for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
        b.vk.pfn_vkResetCommandPool(b.device, b.frames[i].cmd_pool, 0);
        flush_deferred_destroys(b, b.frames[i]);
    }
    invalidate_all_cached_descriptors(b);
    b.scene_touched_this_frame = 0;
    b.composite_touched_this_frame = 0;
    if (force_recreate_rt) {
        create_render_targets(b);
        recreate_promoted_offscreen_textures(b);
    }
    if (dw8_watchdog_set_exempt) dw8_watchdog_set_exempt(DW8_WD_EXEMPT_DRS_RESIZE, 0);
}

bool spv_strict_options_enabled() {
    const char *v = std::getenv("DW8_SPV_STRICT_OPTIONS");
    if (!v || !v[0]) return true; /* Default 1 (enabled) per Phase B M2.2 spec */
    if (std::strcmp(v, "0") == 0 ||
        std::strcmp(v, "false") == 0 || std::strcmp(v, "FALSE") == 0 ||
        std::strcmp(v, "off") == 0   || std::strcmp(v, "OFF") == 0 ||
        std::strcmp(v, "no") == 0    || std::strcmp(v, "NO") == 0) {
        return false;
    }
    return true;
}

dw8_vk_spv_options_t make_runtime_spv_options(uint32_t *out_opt_hash32) {
    dw8_vk_spv_options_t opts = dw8_vk_default_prewarm_opts();
    /* Stage 1 pure Core FP32 baseline on both Host PC and Android: RelaxedPrecision FP16 is opt-in only. */
    opts.disable_fp16 = (env_truthy("DW8_VK_ALLOW_FP16") && !env_truthy("DW8_VK_DISABLE_FP16")) ? 0 : 1;
    if (out_opt_hash32) {
        *out_opt_hash32 = dw8_vk_compute_spv_options_hash32(&opts);
    }
    return opts;
}

bool specialize_respv_ps_words(const respv::Shader &parsed,
                               uint32_t alpha_func,
                               uint32_t ps_srgb_write,
                               std::vector<uint32_t> &out_words) {
    out_words.clear();
    if (parsed.empty()) return false;

    const respv::SpecConstant specs[2] = {
        respv::SpecConstant(DW8_VK_SPEC_ID_ALPHA_FUNC, {alpha_func & DW8_VK_ALPHA_FUNC_MASK}),
        respv::SpecConstant(DW8_VK_SPEC_ID_PS_SRGB_WRITE, {(ps_srgb_write != 0u) ? 1u : 0u}),
    };

    std::vector<uint8_t> opt_bytes;
    respv::Options opts{};
    opts.removeDeadCode = true;
    if (!respv::Optimizer::run(parsed, specs, 2u, opt_bytes, opts) ||
        opt_bytes.size() < 20u || (opt_bytes.size() % sizeof(uint32_t)) != 0u) {
        return false;
    }

    out_words.resize(opt_bytes.size() / sizeof(uint32_t));
    std::memcpy(out_words.data(), opt_bytes.data(), opt_bytes.size());
    return true;
}

CachedSpvEntry *find_prewarm_spv_entry(AdrenoBackend &b, uint64_t bytecode_hash64,
                                       uint32_t expected_opt_hash32, bool strict_opts) {
    auto it = b.prewarm_spv.find(SpvCacheKey{bytecode_hash64, expected_opt_hash32});
    if (it != b.prewarm_spv.end() && !it->second.spv.empty()) {
        if (!strict_opts || (it->second.options_hash32 != 0u &&
                             it->second.options_hash32 == expected_opt_hash32)) {
            return &it->second;
        }
    }
    if (!strict_opts) {
        for (auto &kv : b.prewarm_spv) {
            if (kv.first.bytecode_hash64 == bytecode_hash64 && !kv.second.spv.empty()) {
                return &kv.second;
            }
        }
    }
    return nullptr;
}

} /* namespace dw8::vk */

extern "C" {

int dw8_vk_is_extension_allowed(const char *ext_name) {
    if (!ext_name || !ext_name[0]) return 0;
    for (const char *no_ext : dw8::vk::kForbiddenExts) {
        if (std::strcmp(ext_name, no_ext) == 0) return 0;
    }
    for (const char *ok_ext : dw8::vk::kAllowedY700Exts) {
        if (std::strcmp(ext_name, ok_ext) == 0) return 1;
    }
    return 0;
}

int dw8_vk_direct3d_create9(uint32_t /*sdk_ver*/, uint32_t /*d3d9_obj_id*/) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (b.initialized) return b.active;

    if (env_truthy("DW8_VK_DISABLE") ||
        (env_truthy("DW8_HEADLESS") && !env_truthy("DW8_VK_HEADLESS"))) {
        b.initialized = 1;
        b.active = 0;
        return 0;
    }

    if (!load_vulkan_loader(b.vk)) {
        b.initialized = 1;
        b.active = 0;
        return 0;
    }

    resolve_guarded_vk_out_dims(b.out_width, b.out_height);
    b.bench_cpu_only = env_truthy("DW8_VK_BENCH_CPU_ONLY");
    b.fdm_requested = env_truthy("DW8_VK_ENABLE_FDM") || env_truthy("DW8_VK_ENABLE_PERIPHERAL_FDM");

    /* Default: DW8_VK_ENABLE_DRS=0 and sgsr2_active=0 -> 1:1 3040x1904 */
    b.drs_sweep_active = env_truthy("DW8_DRS_SWEEP");
    if (const char *cd_env = std::getenv("DW8_DRS_COOLDOWN_FRAMES"); cd_env && cd_env[0]) {
        long cd = std::strtol(cd_env, nullptr, 0);
        b.drs_cooldown_frames = (cd > 0) ? static_cast<uint32_t>(cd) : 0u;
    } else {
        b.drs_cooldown_frames = b.drs_sweep_active ? 0u : 120u;
    }
    if (const char *bcr_env = std::getenv("DW8_VK_BREADCRUMBS"); bcr_env && bcr_env[0]) {
        int bm = std::atoi(bcr_env);
        b.breadcrumb_mode = (bm <= 0) ? 0 : ((bm >= 2) ? 2 : 1);
    } else {
        b.breadcrumb_mode = 1;
    }
    b.drs_explicit_env = 0;
    b.drs_explicit_zero = 0;
    const char *drs_env = std::getenv("DW8_VK_ENABLE_DRS");
    if (drs_env && drs_env[0]) {
        b.drs_explicit_env = 1;
        if (std::strcmp(drs_env, "0") == 0) {
            b.drs_explicit_zero = 1;
        }
    }
    int init_drs_level = 0;
    if (!b.drs_explicit_zero && b.drs_explicit_env) {
        const char *lv_env = std::getenv("DW8_VK_DRS_LEVEL");
        if (lv_env && lv_env[0]) {
            init_drs_level = std::max(0, std::min(4, std::atoi(lv_env)));
        } else {
            init_drs_level = 4; /* DW8_VK_ENABLE_DRS=1 defaults to 0.50x 1520x952 */
        }
    }
    b.drs_level = init_drs_level;
    b.telemetry.drs_active = (init_drs_level > 0) ? 1 : 0;
    b.telemetry.sgsr2_active = 0; /* Phase A hard invariant: legacy SGSR2 permanently disabled */
    compute_drs_dims(init_drs_level, b.out_width, b.out_height, b.scene_width, b.scene_height);
    b.telemetry.scene_width = b.scene_width;
    b.telemetry.scene_height = b.scene_height;
    if (const char *pw = std::getenv("DW8_VK_PREWARM_DIR")) {
        if (pw[0]) b.prewarm_dir = pw;
    } else if (const char *pw = std::getenv("DW8_PREWARM_DIR")) {
        if (pw[0]) b.prewarm_dir = pw;
    }

    std::vector<const char *> inst_exts;
#ifdef __ANDROID__
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
    if (b.surface != VK_NULL_HANDLE || env_truthy("DW8_VK_ENABLE_WSI")) {
        inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    }
#endif
    const bool enable_val = env_truthy("DW8_VK_VALIDATION") ||
                            (std::getenv("VK_INSTANCE_LAYERS") != nullptr);
    std::vector<const char *> inst_layers;
    b.validation_layer_active = 0;
    if (enable_val && b.vk.pfn_vkEnumerateInstanceLayerProperties) {
        uint32_t lcnt = 0;
        b.vk.pfn_vkEnumerateInstanceLayerProperties(&lcnt, nullptr);
        std::vector<VkLayerProperties> lprops(lcnt);
        if (lcnt > 0) b.vk.pfn_vkEnumerateInstanceLayerProperties(&lcnt, lprops.data());
        for (const auto &lp : lprops) {
            if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                inst_layers.push_back("VK_LAYER_KHRONOS_validation");
                b.validation_layer_active = 1;
                std::fprintf(stderr,
                             "[vk_adreno] Khronos VVL active: VK_LAYER_KHRONOS_validation (spec=0x%x impl=%u)\n",
                             static_cast<unsigned>(lp.specVersion),
                             static_cast<unsigned>(lp.implementationVersion));
#ifdef __ANDROID__
                __android_log_print(ANDROID_LOG_INFO, "DW8Vk",
                                    "Khronos VVL active: VK_LAYER_KHRONOS_validation (spec=0x%x impl=%u)",
                                    static_cast<unsigned>(lp.specVersion),
                                    static_cast<unsigned>(lp.implementationVersion));
#endif
                break;
            }
        }
        if (!b.validation_layer_active) {
            std::fprintf(stderr,
                         "[vk_adreno] WARNING: DW8_VK_VALIDATION requested but VK_LAYER_KHRONOS_validation layer not found\n");
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "DW8Vk",
                                "WARNING: DW8_VK_VALIDATION requested but VK_LAYER_KHRONOS_validation layer not found");
#endif
        }
    }

    bool has_debug_utils = false;
    if (enable_val && b.vk.pfn_vkEnumerateInstanceExtensionProperties) {
        auto check_ext = [&](const char *layer_name) -> bool {
            uint32_t ecnt = 0;
            if (b.vk.pfn_vkEnumerateInstanceExtensionProperties(layer_name, &ecnt, nullptr) != VK_SUCCESS || ecnt == 0) {
                return false;
            }
            std::vector<VkExtensionProperties> eprops(ecnt);
            if (b.vk.pfn_vkEnumerateInstanceExtensionProperties(layer_name, &ecnt, eprops.data()) != VK_SUCCESS) {
                return false;
            }
            for (const auto &ep : eprops) {
                if (std::strcmp(ep.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                    return true;
                }
            }
            return false;
        };
        has_debug_utils = check_ext(nullptr) ||
                          (b.validation_layer_active && check_ext("VK_LAYER_KHRONOS_validation"));
        if (has_debug_utils) {
            inst_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }
    }

    VkDebugUtilsMessengerCreateInfoEXT dmci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    dmci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    dmci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
    dmci.pfnUserCallback = vk_debug_callback;

    VkApplicationInfo app_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app_info.pApplicationName = "DW8_Y700_Recomp";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "w32_modern_vk_adreno";
    app_info.engineVersion = VK_MAKE_VERSION(1, 4, 0);
    app_info.apiVersion = VK_API_VERSION_1_4;

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (has_debug_utils) ici.pNext = &dmci;
    ici.pApplicationInfo = &app_info;
    ici.enabledLayerCount = static_cast<uint32_t>(inst_layers.size());
    ici.ppEnabledLayerNames = inst_layers.empty() ? nullptr : inst_layers.data();
    ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
    ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();

    if (b.vk.pfn_vkCreateInstance(&ici, nullptr, &b.instance) != VK_SUCCESS) {
        app_info.apiVersion = VK_API_VERSION_1_3;
        if (b.vk.pfn_vkCreateInstance(&ici, nullptr, &b.instance) != VK_SUCCESS) {
            b.validation_layer_active = 0;
            b.initialized = 1;
            b.active = 0;
            return 0;
        }
    }
    resolve_instance_procs(b.vk, b.instance);

    if (has_debug_utils && b.vk.pfn_vkCreateDebugUtilsMessengerEXT) {
        b.vk.pfn_vkCreateDebugUtilsMessengerEXT(b.instance, &dmci, nullptr, &b.debug_messenger);
    }

    uint32_t pd_cnt = 0;
    b.vk.pfn_vkEnumeratePhysicalDevices(b.instance, &pd_cnt, nullptr);
    if (pd_cnt == 0) {
        b.initialized = 1;
        b.active = 0;
        return 0;
    }
    std::vector<VkPhysicalDevice> pds(pd_cnt);
    b.vk.pfn_vkEnumeratePhysicalDevices(b.instance, &pd_cnt, pds.data());
    b.phys = pds[0];
    b.vk.pfn_vkGetPhysicalDeviceProperties(b.phys, &b.phys_props);

    b.enc_ring.init(DW8_VK_ENC_RING_BYTES);
    (void)dw8::vk::rhi_cbs().on_backend_init();
    dw8::vk::rhi_cbs().on_begin_frame(b.out_width, b.out_height);

    b.initialized = 1;
    b.active = 1;
    static bool s_atexit_reg = false;
    if (!s_atexit_reg) {
        s_atexit_reg = true;
        std::atexit(dw8_vk_shutdown);
    }
    return 1;
}

namespace {

struct DefaultRhiEngineState {
    dw8_rhi_pass_kind_t cur_pass = DW8_RHI_PASS_UNKNOWN;
    dw8_rhi_shader_const_view_t consts{};
};

DefaultRhiEngineState g_def_rhi_state;

int def_rhi_init(void) { return 0; }
void def_rhi_shutdown(void) {}
void def_rhi_begin_frame(uint32_t, uint32_t) {
    g_def_rhi_state.cur_pass = DW8_RHI_PASS_UNKNOWN;
}
void def_rhi_end_frame(void) {}
dw8_rhi_pass_kind_t def_rhi_get_pass(void) { return g_def_rhi_state.cur_pass; }
int def_rhi_is_ui_pass(void) { return g_def_rhi_state.cur_pass == DW8_RHI_PASS_UI_2D ? 1 : 0; }
int def_rhi_consume_dof(void) { return 0; }
void def_rhi_notify_draw(int has_rhw, uint32_t prim_count) {
    if (has_rhw) {
        g_def_rhi_state.cur_pass = DW8_RHI_PASS_UI_2D;
    } else if (g_def_rhi_state.cur_pass == DW8_RHI_PASS_UNKNOWN && prim_count > 0u) {
        g_def_rhi_state.cur_pass = DW8_RHI_PASS_GBUFFER_3D;
    }
}
int def_rhi_on_set_transform(uint32_t, const float *mat4x4, float *out_fixed) {
    if (mat4x4 && out_fixed && mat4x4 != out_fixed) {
        std::memcpy(out_fixed, mat4x4, 16u * sizeof(float));
    }
    return 0;
}
void def_mark_dirty(uint16_t &dmin, uint16_t &dmax, uint8_t &dany,
                    uint32_t start, uint32_t count, uint32_t limit) {
    uint32_t end = (start + count > limit) ? limit : (start + count);
    if (!dany) {
        dmin = static_cast<uint16_t>(start);
        dmax = static_cast<uint16_t>(end);
        dany = 1u;
    } else {
        if (start < dmin) dmin = static_cast<uint16_t>(start);
        if (end > dmax) dmax = static_cast<uint16_t>(end);
    }
}
void def_rhi_set_vs_f(uint32_t start, const float *data, uint32_t count) {
    if (!data || count == 0u || start >= 256u) return;
    if (start + count > 256u) count = 256u - start;
    std::memcpy(&g_def_rhi_state.consts.vs_c[start][0], data, count * 4u * sizeof(float));
    def_mark_dirty(g_def_rhi_state.consts.dirty_vs_min, g_def_rhi_state.consts.dirty_vs_max,
                   g_def_rhi_state.consts.vs_dirty_any, start, count, 256u);
    g_def_rhi_state.consts.vs_generation++;
}
void def_rhi_set_ps_f(uint32_t start, const float *data, uint32_t count) {
    if (!data || count == 0u || start >= 224u) return;
    if (start + count > 224u) count = 224u - start;
    std::memcpy(&g_def_rhi_state.consts.ps_c[start][0], data, count * 4u * sizeof(float));
    def_mark_dirty(g_def_rhi_state.consts.dirty_ps_min, g_def_rhi_state.consts.dirty_ps_max,
                   g_def_rhi_state.consts.ps_dirty_any, start, count, 224u);
    g_def_rhi_state.consts.ps_generation++;
}
void def_rhi_set_vs_i(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    if (start + count > 16u) count = 16u - start;
    std::memcpy(&g_def_rhi_state.consts.vs_i[start][0], data, count * 4u * sizeof(int32_t));
    g_def_rhi_state.consts.vs_aux_dirty = 1u;
}
void def_rhi_set_ps_i(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    if (start + count > 16u) count = 16u - start;
    std::memcpy(&g_def_rhi_state.consts.ps_i[start][0], data, count * 4u * sizeof(int32_t));
    g_def_rhi_state.consts.ps_aux_dirty = 1u;
}
void def_rhi_set_vs_b(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    for (uint32_t i = 0; i < count && (start + i) < 16u; ++i) {
        const uint32_t bit = 1u << (start + i);
        if (data[i]) g_def_rhi_state.consts.vs_bool_mask |= bit;
        else g_def_rhi_state.consts.vs_bool_mask &= ~bit;
    }
    g_def_rhi_state.consts.vs_aux_dirty = 1u;
}
void def_rhi_set_ps_b(uint32_t start, const int32_t *data, uint32_t count) {
    if (!data || count == 0u || start >= 16u) return;
    for (uint32_t i = 0; i < count && (start + i) < 16u; ++i) {
        const uint32_t bit = 1u << (start + i);
        if (data[i]) g_def_rhi_state.consts.ps_bool_mask |= bit;
        else g_def_rhi_state.consts.ps_bool_mask &= ~bit;
    }
    g_def_rhi_state.consts.ps_aux_dirty = 1u;
}
const dw8_rhi_shader_const_view_t *def_rhi_get_const_state(void) {
    return &g_def_rhi_state.consts;
}
int def_rhi_coalesce_dirty(uint32_t *out_vs_min, uint32_t *out_vs_cnt,
                           uint32_t *out_ps_min, uint32_t *out_ps_cnt) {
    int mask = 0;
    if (out_vs_min) *out_vs_min = 0u;
    if (out_vs_cnt) *out_vs_cnt = 0u;
    if (out_ps_min) *out_ps_min = 0u;
    if (out_ps_cnt) *out_ps_cnt = 0u;
    if (g_def_rhi_state.consts.vs_dirty_any) {
        if (out_vs_min) *out_vs_min = g_def_rhi_state.consts.dirty_vs_min;
        if (out_vs_cnt) *out_vs_cnt = g_def_rhi_state.consts.dirty_vs_max - g_def_rhi_state.consts.dirty_vs_min;
        g_def_rhi_state.consts.dirty_vs_min = 0u;
        g_def_rhi_state.consts.dirty_vs_max = 0u;
        g_def_rhi_state.consts.vs_dirty_any = 0u;
        mask |= 1;
    }
    if (g_def_rhi_state.consts.ps_dirty_any) {
        if (out_ps_min) *out_ps_min = g_def_rhi_state.consts.dirty_ps_min;
        if (out_ps_cnt) *out_ps_cnt = g_def_rhi_state.consts.dirty_ps_max - g_def_rhi_state.consts.dirty_ps_min;
        g_def_rhi_state.consts.dirty_ps_min = 0u;
        g_def_rhi_state.consts.dirty_ps_max = 0u;
        g_def_rhi_state.consts.ps_dirty_any = 0u;
        mask |= 2;
    }
    if (g_def_rhi_state.consts.vs_aux_dirty || g_def_rhi_state.consts.ps_aux_dirty) {
        g_def_rhi_state.consts.vs_aux_dirty = 0u;
        g_def_rhi_state.consts.ps_aux_dirty = 0u;
        mask |= 4;
    }
    return mask;
}
int def_rhi_read_frame_step(uint32_t *out_step, uint32_t *out_cutscene) {
    if (out_step) *out_step = 0u;
    if (out_cutscene) *out_cutscene = 0u;
    return 0;
}
void def_rhi_write_frame_step(uint32_t) {}

constexpr dw8_rhi_engine_callbacks_t kDefaultRhiCallbacks = {
    def_rhi_init,
    def_rhi_shutdown,
    def_rhi_begin_frame,
    def_rhi_end_frame,
    def_rhi_get_pass,
    def_rhi_is_ui_pass,
    def_rhi_consume_dof,
    def_rhi_notify_draw,
    def_rhi_on_set_transform,
    def_rhi_set_vs_f,
    def_rhi_set_ps_f,
    def_rhi_set_vs_i,
    def_rhi_set_ps_i,
    def_rhi_set_vs_b,
    def_rhi_set_ps_b,
    def_rhi_get_const_state,
    def_rhi_coalesce_dirty,
    def_rhi_read_frame_step,
    def_rhi_write_frame_step,
};

dw8_rhi_engine_callbacks_t g_active_rhi_cbs = kDefaultRhiCallbacks;

} /* namespace */

void dw8_vk_register_engine_callbacks(const dw8_rhi_engine_callbacks_t *cbs) {
    dw8_rhi_engine_callbacks_t next = kDefaultRhiCallbacks;
    if (cbs) {
        if (cbs->on_backend_init)          next.on_backend_init          = cbs->on_backend_init;
        if (cbs->on_backend_shutdown)      next.on_backend_shutdown      = cbs->on_backend_shutdown;
        if (cbs->on_begin_frame)           next.on_begin_frame           = cbs->on_begin_frame;
        if (cbs->on_end_frame)             next.on_end_frame             = cbs->on_end_frame;
        if (cbs->get_current_pass)         next.get_current_pass         = cbs->get_current_pass;
        if (cbs->is_ui_pass)               next.is_ui_pass               = cbs->is_ui_pass;
        if (cbs->consume_dof_pass_flag)    next.consume_dof_pass_flag    = cbs->consume_dof_pass_flag;
        if (cbs->notify_draw)              next.notify_draw              = cbs->notify_draw;
        if (cbs->on_set_transform)         next.on_set_transform         = cbs->on_set_transform;
        if (cbs->const_set_vs_f)           next.const_set_vs_f           = cbs->const_set_vs_f;
        if (cbs->const_set_ps_f)           next.const_set_ps_f           = cbs->const_set_ps_f;
        if (cbs->const_set_vs_i)           next.const_set_vs_i           = cbs->const_set_vs_i;
        if (cbs->const_set_ps_i)           next.const_set_ps_i           = cbs->const_set_ps_i;
        if (cbs->const_set_vs_b)           next.const_set_vs_b           = cbs->const_set_vs_b;
        if (cbs->const_set_ps_b)           next.const_set_ps_b           = cbs->const_set_ps_b;
        if (cbs->get_const_state)          next.get_const_state          = cbs->get_const_state;
        if (cbs->coalesce_dirty_constants) next.coalesce_dirty_constants = cbs->coalesce_dirty_constants;
        if (cbs->read_frame_step_state)    next.read_frame_step_state    = cbs->read_frame_step_state;
        if (cbs->write_frame_step_state)   next.write_frame_step_state   = cbs->write_frame_step_state;
    }
    g_active_rhi_cbs = next;
}

const dw8_rhi_engine_callbacks_t *dw8_vk_get_engine_callbacks(void) {
    return &g_active_rhi_cbs;
}

int dw8_vk_is_active(void) {
    return dw8::vk::backend().active;
}

void dw8_vk_shutdown(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.initialized) return;

    const uint64_t total_clear_ops = g_vk_clear_ops.exchange(0ULL, std::memory_order_relaxed);
    const uint64_t total_multi_clears = g_vk_multi_rect_clears.exchange(0ULL, std::memory_order_relaxed);
    if (total_clear_ops > 0ULL || total_multi_clears > 0ULL) {
        std::fprintf(stderr,
                     "[vk_adreno] Clear telemetry: clear_ops=%llu multi_rect_2p_clears=%llu\n",
                     static_cast<unsigned long long>(total_clear_ops),
                     static_cast<unsigned long long>(total_multi_clears));
    }
    g_last_logged_out_w = 0u;
    g_last_logged_out_h = 0u;
    g_last_logged_out_mode[0] = '\0';

    if (b.device != VK_NULL_HANDLE) {
        const char *save_dir = std::getenv("DW8_VK_SAVE_PREWARM_DIR");
        if (env_truthy("DW8_VK_ENABLE_PREWARM") || (save_dir && save_dir[0])) {
            dw8_vk_save_prewarm_caches((save_dir && save_dir[0]) ? save_dir : b.prewarm_dir.c_str());
        }
        destroy_device_objects(b, false);
    }
    if (b.surface != VK_NULL_HANDLE && b.vk.pfn_vkDestroySurfaceKHR) {
        b.vk.pfn_vkDestroySurfaceKHR(b.instance, b.surface, nullptr);
        b.surface = VK_NULL_HANDLE;
    }
    if (b.debug_messenger != VK_NULL_HANDLE && b.vk.pfn_vkDestroyDebugUtilsMessengerEXT) {
        b.vk.pfn_vkDestroyDebugUtilsMessengerEXT(b.instance, b.debug_messenger, nullptr);
        b.debug_messenger = VK_NULL_HANDLE;
    }
    if (b.instance != VK_NULL_HANDLE && b.vk.pfn_vkDestroyInstance) {
        b.vk.pfn_vkDestroyInstance(b.instance, nullptr);
        b.instance = VK_NULL_HANDLE;
    }
    b.enc_ring.shutdown();
    dw8::vk::rhi_cbs().on_backend_shutdown();
    b.prewarm_pso_keys.clear();
    b.prewarm_pso_attrs.clear();
    b.pso_attrs.clear();
    b.learned_pso_attrs.clear();
    b.vdecls.clear();
    b.loaded_pipeline_cache_blob.clear();
    b.loaded_pipeline_cache_blob.shrink_to_fit();
    b.pso_cache_loaded_valid = false;
    b.pso_cache_self_heal_pending = false;
    b.in_pso_prewarm = 0;
    b.pso_cache_uuid_mismatches = 0;
    b.pso_cache_self_heals = 0;
    b.pso_prewarm_last_threads = 0;
    b.pso_prewarm_last_compiled = 0;
    b.pso_prewarm_merge_calls = 0;
    b.pso_prewarm_last_ms = 0.0;
    b.pso_prewarm_last_wd_exempt = false;
    b.pso_prewarm_last_out_of_lock = false;
    b.user_learned_loaded_records = 0;
    b.user_learned_appended_records = 0;
    b.user_learned_compactions = 0;
    b.user_learned_bad_tail_truncations = 0;
    b.user_learned_bad_tail_bytes = 0;
    b.vuid_errors.store(0, std::memory_order_relaxed);
    b.validation_layer_active = 0;
    b.telemetry = dw8_vk_telemetry_t{};
    b.active = 0;
    b.initialized = 0;
}

int dw8_vk_is_validation_layer_active(void) {
    return dw8::vk::backend().validation_layer_active;
}

namespace {
bool sync_surface_and_swapchain_locked(dw8::vk::AdrenoBackend &b,
                                       void *native_window,
                                       uint32_t width,
                                       uint32_t height,
                                       uint64_t generation,
                                       bool manage_swapchain) {
    using namespace dw8::vk;
    const bool has_lease_api = (dw8_android_get_active_bound_gen != nullptr);
    const uint32_t active_bound_gen = has_lease_api ? dw8_android_get_active_bound_gen() : 0u;
    const bool gen_changed = has_lease_api
                                 ? (static_cast<uint32_t>(b.surface_gen) != active_bound_gen || active_bound_gen == 0u)
                                 : (native_window != b.native_window || generation != b.surface_gen);

    if (gen_changed || native_window == nullptr || (!manage_swapchain && b.surface == VK_NULL_HANDLE)) {
        if (manage_swapchain) {
            destroy_swapchain_only(b);
        }
#ifdef __ANDROID__
        if (b.surface != VK_NULL_HANDLE && b.vk.pfn_vkDestroySurfaceKHR) {
            b.vk.pfn_vkDestroySurfaceKHR(b.instance, b.surface, nullptr);
            b.surface = VK_NULL_HANDLE;
        }
        if (native_window && b.vk.pfn_vkCreateAndroidSurfaceKHR) {
            VkAndroidSurfaceCreateInfoKHR asci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
            asci.window = static_cast<ANativeWindow *>(native_window);
            if (b.vk.pfn_vkCreateAndroidSurfaceKHR(b.instance, &asci, nullptr, &b.surface) == VK_SUCCESS) {
                b.native_window = native_window;
                b.surface_gen = has_lease_api ? active_bound_gen : generation;
            }
        } else {
            b.native_window = native_window;
            b.surface_gen = has_lease_api ? active_bound_gen : generation;
        }
#else
        b.native_window = native_window;
        b.surface_gen = has_lease_api ? active_bound_gen : generation;
#endif
    } else if (manage_swapchain && (width != b.out_width || height != b.out_height)) {
        destroy_swapchain_only(b);
    }

    if (width >= 640u && height >= 480u) {
        b.out_width = width;
        b.out_height = height;
        compute_drs_dims(b.telemetry.drs_active ? b.drs_level : 0,
                         b.out_width, b.out_height, b.scene_width, b.scene_height);
        b.telemetry.scene_width = b.scene_width;
        b.telemetry.scene_height = b.scene_height;
    }

    if (!manage_swapchain) {
        return (b.surface != VK_NULL_HANDLE);
    }
    return (b.swapchain != VK_NULL_HANDLE) ? true : create_swapchain_only(b);
}
} // namespace

int dw8_vk_d3d9_create_device(uint32_t /*adapter*/, uint32_t /*dev_type*/, uint32_t /*focus_hwnd*/,
                              uint32_t /*behavior_flags*/, uint32_t width, uint32_t height,
                              uint32_t backbuf_fmt, uint32_t ds_fmt, int /*windowed*/,
                              uint32_t *out_dev_handle) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::unique_lock<std::recursive_mutex> lk(b.mtx);
    if (!b.active) return 0;

    if (width >= 640u && height >= 480u && env_truthy("DW8_VK_RESPECT_GUEST_SIZE")) {
        b.out_width = width;
        b.out_height = height;
    } else {
        resolve_guarded_vk_out_dims(b.out_width, b.out_height);
    }
    b.guest_bb_w = (width > 0u) ? width : 1920u;
    b.guest_bb_h = (height > 0u) ? height : 1200u;
    b.cur_vp_x = 0u;
    b.cur_vp_y = 0u;
    b.cur_vp_w = b.guest_bb_w;
    b.cur_vp_h = b.guest_bb_h;
    b.cur_vp_minz = 0.0f;
    b.cur_vp_maxz = 1.0f;
    b.scissor_enable = 0;
    b.cur_scissor = {{0, 0}, {b.guest_bb_w, b.guest_bb_h}};
    reset_gamma_ramp_identity(b);
    init_default_d3d9_states(b);
    compute_drs_dims(b.telemetry.drs_active ? b.drs_level : 0,
                     b.out_width, b.out_height, b.scene_width, b.scene_height);
    b.telemetry.scene_width = b.scene_width;
    b.telemetry.scene_height = b.scene_height;
    b.telemetry.sgsr2_active = 0;
    b.backbuf_d3d_fmt = backbuf_fmt ? backbuf_fmt : 21u;
    b.depth_d3d_fmt = ds_fmt ? ds_fmt : 75u;

#ifdef __ANDROID__
    if (b.surface == VK_NULL_HANDLE && dw8_android_get_native_window) {
        void *win = dw8_android_get_native_window();
        const uint32_t bound_gen = dw8_android_get_active_bound_gen ? dw8_android_get_active_bound_gen() : 1u;
        if (win) {
            (void)sync_surface_and_swapchain_locked(b, win, 0u, 0u, bound_gen, false);
        }
    }
#endif

    if (b.device == VK_NULL_HANDLE) {
        if (!create_vulkan_device(b)) return 0;
        if (!init_device_objects_locked(b)) return 0;
        /* M2.4 / ERR-B04: Execute read-only VkShaderModule build + parallel PSO prewarm OUTSIDE b.mtx */
        lk.unlock();
        parallel_prewarm_psos(b);
        lk.lock();
        start_enc_worker(b);
    } else {
        end_rendering_if_active(b);
        flush_enc_worker(b);
        if (b.recording_frame) {
            b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
            b.recording_frame = 0;
        }
        b.vk.pfn_vkDeviceWaitIdle(b.device);
        for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
            b.vk.pfn_vkResetCommandPool(b.device, b.frames[i].cmd_pool, 0);
            flush_deferred_destroys(b, b.frames[i]);
        }
        std::memset(b.bound_rt, 0, sizeof(b.bound_rt));
        b.bound_ds = 0;
        std::memset(b.bound_tex, 0, sizeof(b.bound_tex));
        b.bound_vs = 0;
        b.bound_ps = 0;
        b.scene_touched_this_frame = 0;
        b.composite_touched_this_frame = 0;
    }

    /* Pin DW8_Render AFTER vkCreateDevice so software rasterizer worker pools (e.g. Lavapipe LP_NUM_THREADS=8)
     * do not inherit a single-core Oryon vCPU pin while DW8_Render/Main/VkEnc remain strictly pinned. */
    if (dw8_sched_register_render_thread) dw8_sched_register_render_thread();
    else if (dw8_sched_pin_render_thread) dw8_sched_pin_render_thread();

    if (out_dev_handle) *out_dev_handle = 1u;
    return 1;
}

int dw8_vk_d3d9_reset(uint32_t width, uint32_t height, uint32_t backbuf_fmt,
                      uint32_t ds_fmt, int /*windowed*/) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;
    end_rendering_if_active(b);
    flush_enc_worker(b);
    if (b.recording_frame) {
        b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
        b.recording_frame = 0;
    }
    b.vk.pfn_vkDeviceWaitIdle(b.device);
    for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
        b.vk.pfn_vkResetCommandPool(b.device, b.frames[i].cmd_pool, 0);
        flush_deferred_destroys(b, b.frames[i]);
    }
    b.scene_touched_this_frame = 0;
    b.composite_touched_this_frame = 0;
    if (width >= 640u && height >= 480u && env_truthy("DW8_VK_RESPECT_GUEST_SIZE")) {
        b.out_width = width;
        b.out_height = height;
    } else {
        resolve_guarded_vk_out_dims(b.out_width, b.out_height);
    }
    compute_drs_dims(b.telemetry.drs_active ? b.drs_level : 0,
                     b.out_width, b.out_height, b.scene_width, b.scene_height);
    b.telemetry.scene_width = b.scene_width;
    b.telemetry.scene_height = b.scene_height;
    if (width > 0u && height > 0u) {
        b.guest_bb_w = width;
        b.guest_bb_h = height;
    }
    b.cur_vp_x = 0u;
    b.cur_vp_y = 0u;
    b.cur_vp_w = b.guest_bb_w;
    b.cur_vp_h = b.guest_bb_h;
    b.cur_vp_minz = 0.0f;
    b.cur_vp_maxz = 1.0f;
    b.scissor_enable = 0;
    b.cur_scissor = {{0, 0}, {b.guest_bb_w, b.guest_bb_h}};
    std::memset(b.bound_rt, 0, sizeof(b.bound_rt));
    b.bound_ds = 0u;
    std::memset(b.bound_tex, 0, sizeof(b.bound_tex));
    b.bound_dmap_tex = 0u;
    std::memset(b.bound_vb, 0, sizeof(b.bound_vb));
    std::memset(b.bound_vb_off, 0, sizeof(b.bound_vb_off));
    std::memset(b.bound_vb_stride, 0, sizeof(b.bound_vb_stride));
    dw8_vk_reset_stream_source_freq();
    b.bound_ib = 0u;
    b.bound_vdecl = 0u;
    b.bound_fvf = 0u;
    b.bound_vs = 0u;
    b.bound_ps = 0u;
    std::memset(b.clip_planes, 0, sizeof(b.clip_planes));
    b.clip_planes_dirty = 1;
    reset_gamma_ramp_identity(b);
    init_default_d3d9_states(b);
    b.backbuf_d3d_fmt = backbuf_fmt ? backbuf_fmt : b.backbuf_d3d_fmt;
    b.depth_d3d_fmt = ds_fmt ? ds_fmt : b.depth_d3d_fmt;
    invalidate_all_cached_descriptors(b);
    destroy_swapchain_only(b);
    create_swapchain_only(b);
    create_render_targets(b);
    recreate_promoted_offscreen_textures(b);
    return 1;
}

void dw8_vk_wait_idle_for_surface_loss(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    flush_enc_worker(b);
    if (b.device != VK_NULL_HANDLE && b.vk.pfn_vkDeviceWaitIdle) {
        b.vk.pfn_vkDeviceWaitIdle(b.device);
    }
}

void dw8_vk_notify_surface_changed(void *native_window, uint32_t width, uint32_t height, uint64_t generation) {
    dw8_vk_hot_recover_swapchain(native_window, width, height, generation);
}

void dw8_vk_adreno_wait_idle_for_surface_loss(void) {
    dw8_vk_wait_idle_for_surface_loss();
}

void dw8_vk_adreno_notify_surface_changed(uint32_t surface_gen) {
    void *win = nullptr;
    uint32_t w = 0, h = 0;
    if (dw8_android_get_native_window) win = dw8_android_get_native_window();
    if (dw8_android_get_window_size) dw8_android_get_window_size(&w, &h);
    dw8_vk_hot_recover_swapchain(win, w, h, surface_gen);
}

void dw8_vk_adreno_set_thermal_mode(int prefer_power_eff, int enable_fdm_32x32, int enable_drs_sgsr) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    /* M2.7 / NEW-B03: Decouple prefer_power_eff / thermal level from FDM enablement. */
    int level = enable_drs_sgsr ? 3 : (enable_fdm_32x32 ? 2 : (prefer_power_eff ? 1 : 0));
    b.thermal_level = level;
    b.telemetry.thermal_level = level;
    b.telemetry.sgsr2_active = 0; /* Phase A hard invariant */
    /* Never force FDM on from thermal governor on Adreno 840 (corrupts outer 2x2 border tiles). */
    const int want_fdm = (b.has_fdm != 0) &&
                         (env_truthy("DW8_VK_ENABLE_FDM") || env_truthy("DW8_VK_ENABLE_PERIPHERAL_FDM"));
    const bool fdm_changed = (want_fdm != b.fdm_requested);
    b.fdm_requested = want_fdm;

    const char *drs_env = std::getenv("DW8_VK_ENABLE_DRS");
    const bool explicit_zero = (drs_env && drs_env[0] && std::strcmp(drs_env, "0") == 0);
    const bool allow_thermal_drs = env_truthy("DW8_VK_ALLOW_THERMAL_DRS") && !explicit_zero;
    int target_level = b.drs_level;
    int want_drs = b.telemetry.drs_active;
    if (explicit_zero) {
        target_level = 0;
        want_drs = 0;
    } else if (enable_drs_sgsr && allow_thermal_drs) {
        target_level = 2; /* Thermal emergency DRS target = 2280x1428 (0.75x) */
        want_drs = 1;
    } else if (drs_env && drs_env[0] && !explicit_zero) {
        const char *lv_env = std::getenv("DW8_VK_DRS_LEVEL");
        target_level = (lv_env && lv_env[0]) ? std::max(0, std::min(4, std::atoi(lv_env))) : 4;
        want_drs = (target_level > 0) ? 1 : 0;
    } else if (!enable_drs_sgsr) {
        target_level = 0;
        want_drs = 0;
    }

    const bool drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active);
    const bool cooldown_ok = b.drs_sweep_active || b.drs_cooldown_frames == 0u ||
                             (b.monotonic_frame_counter == 0u) ||
                             (b.monotonic_frame_counter - b.drs_last_switch_frame >= b.drs_cooldown_frames);
    if (drs_changed && cooldown_ok) {
        apply_drs_resize_now(b, target_level, want_drs, true);
    } else if (fdm_changed && b.has_fdm && b.device != VK_NULL_HANDLE) {
        end_rendering_if_active(b);
        flush_enc_worker(b);
        if (b.recording_frame) {
            b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
            b.recording_frame = 0;
        }
        b.vk.pfn_vkDeviceWaitIdle(b.device);
        for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
            b.vk.pfn_vkResetCommandPool(b.device, b.frames[i].cmd_pool, 0);
            flush_deferred_destroys(b, b.frames[i]);
        }
        create_render_targets(b);
    }
    b.telemetry.fdm_active = (b.has_fdm && b.fdm_requested && b.fdm_map.image != VK_NULL_HANDLE) ? 1 : 0;
}

int dw8_vk_hot_recover_swapchain(void *native_window, uint32_t width, uint32_t height, uint64_t generation) {
    using namespace dw8::vk;
    auto t0 = std::chrono::steady_clock::now();
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active || b.device == VK_NULL_HANDLE) return 0;

    flush_enc_worker(b);
    b.vk.pfn_vkDeviceWaitIdle(b.device);

    bool ok = sync_surface_and_swapchain_locked(b, native_window, width, height, generation, true);
    auto t1 = std::chrono::steady_clock::now();
    b.telemetry.last_hot_recovery_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    b.telemetry.hot_swapchain_recoveries++;
    return ok ? 1 : 0;
}

int dw8_vk_handle_device_lost(void) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    if (!b.active) return 0;

    dump_device_fault_and_breadcrumbs(b, "VK_ERROR_DEVICE_LOST");
    destroy_device_objects(b, true);
    if (!create_vulkan_device(b)) return 0;
    if (!init_device_objects(b)) return 0;

    /* 1. Recreate shadowed shaders from CPU SPIR-V */
    for (auto &kv : b.shaders) {
        ShaderObj &s = kv.second;
        s.trimmed_ps_modules.clear();
        s.spec_ps_modules.clear();
        if (!s.spv_words.empty()) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = s.spv_words.size() * sizeof(uint32_t);
            smci.pCode = s.spv_words.data();
            b.vk.pfn_vkCreateShaderModule(b.device, &smci, nullptr, &s.module);
        }
    }

    /* 2. Recreate shadowed vertex/index buffers */
    for (auto &kv : b.buffers) {
        BufferObj &bo = kv.second;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = std::max<uint32_t>(bo.size, 64u);
        bci.usage = bo.is_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (b.vk.pfn_vkCreateBuffer(b.device, &bci, nullptr, &bo.buf) == VK_SUCCESS) {
            VkMemoryRequirements mr{};
            b.vk.pfn_vkGetBufferMemoryRequirements(b.device, bo.buf, &mr);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = find_memory_type_exact(
                mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.mem_type_wc);
            if (b.vk.pfn_vkAllocateMemory(b.device, &mai, nullptr, &bo.mem) == VK_SUCCESS) {
                b.vk.pfn_vkBindBufferMemory(b.device, bo.buf, bo.mem, 0);
                if (b.vk.pfn_vkMapMemory(b.device, bo.mem, 0, bo.size, 0, &bo.mapped) == VK_SUCCESS &&
                    bo.mapped && !bo.shadow.empty()) {
                    std::memcpy(bo.mapped, bo.shadow.data(), std::min<size_t>(bo.size, bo.shadow.size()));
                }
            }
        }
    }

    /* 3. Recreate shadowed 2D / Cube / Volume textures */
    for (auto &kv : b.textures) {
        TextureObj &tex = kv.second;
        VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (tex.is_depth) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        else if (tex.is_rt) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

        VkImageCreateFlags cflags = (!tex.is_depth && !tex.is_3d &&
                                     srgb_counterpart_format(tex.vk_fmt) != VK_FORMAT_UNDEFINED)
                                        ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
        if (tex.is_cube) cflags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VkImageAspectFlags asp = tex.is_depth
                                     ? vk_depth_aspect_for_format(tex.vk_fmt)
                                     : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageType itype = tex.is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        VkImageViewType vtype = tex.is_cube ? VK_IMAGE_VIEW_TYPE_CUBE
                                            : (tex.is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D);
        allocate_image_with_tile_fallback(tex, cflags, u,
                                          tex.width ? tex.width : 1u,
                                          tex.height ? tex.height : 1u,
                                          tex.vk_fmt, asp,
                                          tex.depth ? tex.depth : 1u,
                                          tex.array_layers ? tex.array_layers : 1u,
                                          itype, vtype);

        const bool has_shadows = (!tex.shadow_layers.empty() || !tex.shadow_extra_mips.empty());
        if (tex.image != VK_NULL_HANDLE && has_shadows && b.dma_ring_ptr && b.xfer_cmd != VK_NULL_HANDLE) {
            auto submit_and_wait_xfer = [&]() {
                b.vk.pfn_vkEndCommandBuffer(b.xfer_cmd);
                uint64_t sv_sub = ++b.dma_timeline_val;
                VkCommandBufferSubmitInfo cbsi_s{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
                cbsi_s.commandBuffer = b.xfer_cmd;
                VkSemaphoreSubmitInfo sig_s{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                sig_s.semaphore = b.dma_timeline_sem;
                sig_s.value = sv_sub;
                sig_s.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                VkSubmitInfo2 si2_s{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
                si2_s.commandBufferInfoCount = 1;
                si2_s.pCommandBufferInfos = &cbsi_s;
                si2_s.signalSemaphoreInfoCount = 1;
                si2_s.pSignalSemaphoreInfos = &sig_s;
                b.vk.pfn_vkQueueSubmit2(b.xfer_queue, 1, &si2_s, VK_NULL_HANDLE);
                VkSemaphoreWaitInfo swi_s{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                swi_s.semaphoreCount = 1;
                swi_s.pSemaphores = &b.dma_timeline_sem;
                swi_s.pValues = &sv_sub;
                b.vk.pfn_vkWaitSemaphores(b.device, &swi_s, 2000000000ULL);
                b.dma_ring_cursor = 0u;
            };

            b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
            VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);

            VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            pre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
            pre.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            pre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.image = tex.image;
            pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, tex.array_layers ? tex.array_layers : 1u};
            VkDependencyInfo di_pre{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di_pre.imageMemoryBarrierCount = 1;
            di_pre.pImageMemoryBarriers = &pre;
            b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di_pre);

            const bool is_bc = (tex.is_native_bc != 0u) || is_bc_vk_format(tex.vk_fmt);
            const uint32_t max_layers = tex.array_layers ? tex.array_layers : 1u;

            for (uint32_t layer = 0; layer < static_cast<uint32_t>(tex.shadow_layers.size()) && layer < max_layers; ++layer) {
                const auto &px = tex.shadow_layers[layer];
                const uint32_t lw = tex.shadow_w ? tex.shadow_w : tex.width;
                const uint32_t lh = tex.shadow_h ? tex.shadow_h : tex.height;
                const uint32_t ld = tex.is_3d ? (tex.shadow_d ? tex.shadow_d : tex.depth) : 1u;
                /* Strict 4x4 block math ((lw+3)/4)*((lh+3)/4)*block_bytes for native BC1-5 (RT-08) */
                const uint64_t need64 = vk_fmt_level_bytes(tex.vk_fmt, lw, lh, ld);
                if (px.empty() || need64 == 0ULL || px.size() < need64 || need64 > DW8_VK_DMA_RING_BYTES) continue;
                const uint32_t copy_sz = static_cast<uint32_t>(need64);
                if (b.dma_ring_cursor + copy_sz > DW8_VK_DMA_RING_BYTES) {
                    submit_and_wait_xfer();
                    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
                    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);
                }
                uint32_t off = b.dma_ring_cursor;
                std::memcpy(b.dma_ring_ptr + off, px.data(), copy_sz);
                b.dma_ring_cursor = (off + copy_sz + 255u) & ~255u;
                VkBufferImageCopy bic{};
                bic.bufferOffset = off;
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
                bic.imageExtent = {lw, lh, ld};
                b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

                /* Regenerate 2x2 box-filtered sub-mips ONLY for uncompressed 4-Bpp 2D/Cube textures without explicit mips */
                if (!is_bc && tex.levels > 1u && !tex.is_3d &&
                    (tex.uploaded_mip_mask & ~1u) == 0u &&
                    tex.shadow_bpp == 4u &&
                    px.size() >= static_cast<size_t>(lw) * lh * 4u) {
                    uint32_t prev_off = off;
                    uint32_t prev_w = lw;
                    uint32_t prev_h = lh;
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
                        mbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, layer, 1};
                        mbic.imageExtent = {mw, mh, 1};
                        b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &mbic);
                        b.dma_ring_cursor = (moff + mbytes + 255u) & ~255u;
                        prev_off = moff;
                        prev_w = mw;
                        prev_h = mh;
                    }
                }
            }

            /* Restore explicitly uploaded level > 0 sub-mips (incl. native BC & 3D volume mips) */
            for (const ShadowMipSlice &sm : tex.shadow_extra_mips) {
                if (sm.level == 0u || sm.level >= tex.levels || sm.layer >= max_layers || sm.bytes.empty()) continue;
                const uint64_t sm_need64 = vk_fmt_level_bytes(tex.vk_fmt, sm.w, sm.h, sm.d);
                if (sm_need64 == 0ULL || sm.bytes.size() < sm_need64 || sm_need64 > DW8_VK_DMA_RING_BYTES) continue;
                const uint32_t sm_sz = static_cast<uint32_t>(sm_need64);
                if (b.dma_ring_cursor + sm_sz > DW8_VK_DMA_RING_BYTES) {
                    submit_and_wait_xfer();
                    b.vk.pfn_vkResetCommandPool(b.device, b.xfer_cmd_pool, 0);
                    b.vk.pfn_vkBeginCommandBuffer(b.xfer_cmd, &cbbi);
                }
                const uint32_t sm_off = b.dma_ring_cursor;
                std::memcpy(b.dma_ring_ptr + sm_off, sm.bytes.data(), sm_sz);
                b.dma_ring_cursor = (sm_off + sm_sz + 255u) & ~255u;
                VkBufferImageCopy sm_bic{};
                sm_bic.bufferOffset = sm_off;
                sm_bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, sm.level, sm.layer, 1};
                sm_bic.imageExtent = {sm.w, sm.h, sm.d ? sm.d : 1u};
                b.vk.pfn_vkCmdCopyBufferToImage(b.xfer_cmd, b.dma_ring_buf, tex.image,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &sm_bic);
            }

            VkImageMemoryBarrier2 post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            post.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            post.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            post.dstStageMask = b.has_dedicated_xfer_qf
                                    ? VK_PIPELINE_STAGE_2_NONE
                                    : (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
            post.dstAccessMask = b.has_dedicated_xfer_qf ? 0 : VK_ACCESS_2_SHADER_READ_BIT;
            post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            post.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.image = tex.image;
            post.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, max_layers};
            VkDependencyInfo di_post{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di_post.imageMemoryBarrierCount = 1;
            di_post.pImageMemoryBarriers = &post;
            b.vk.pfn_vkCmdPipelineBarrier2(b.xfer_cmd, &di_post);
            tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            submit_and_wait_xfer();
        } else {
            tex.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    b.recording_frame = 0;
    b.rendering_active = 0;
    b.telemetry.device_lost_recoveries++;
    return 1;
}

void dw8_vk_set_thermal_level(int level) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    b.thermal_level = level;
    b.telemetry.thermal_level = level;
    b.telemetry.sgsr2_active = 0; /* Phase A hard invariant */
    /* M2.7 / NEW-B03: Never force FDM on purely from thermal_level >= 2. */
    const int want_fdm = env_truthy("DW8_VK_ENABLE_FDM") || env_truthy("DW8_VK_ENABLE_PERIPHERAL_FDM");
    const bool fdm_changed = (want_fdm != b.fdm_requested);
    b.fdm_requested = want_fdm;

    /* Respect explicit DW8_VK_ENABLE_DRS=0 even under CRITICAL thermal (RC-03).
     * Only allow thermal DRS when DW8_VK_ALLOW_THERMAL_DRS=1 and ENABLE_DRS != "0". */
    const char *drs_env = std::getenv("DW8_VK_ENABLE_DRS");
    const bool explicit_zero = (drs_env && drs_env[0] && std::strcmp(drs_env, "0") == 0);
    const bool allow_thermal_drs = env_truthy("DW8_VK_ALLOW_THERMAL_DRS") && !explicit_zero;
    int target_level = b.drs_level;
    int want_drs = b.telemetry.drs_active;
    if (explicit_zero) {
        target_level = 0;
        want_drs = 0;
    } else if (level >= 3 && allow_thermal_drs) {
        target_level = 2; /* Thermal emergency DRS target = 2280x1428 (0.75x) */
        want_drs = 1;
    } else if (drs_env && drs_env[0] && !explicit_zero) {
        const char *lv_env = std::getenv("DW8_VK_DRS_LEVEL");
        target_level = (lv_env && lv_env[0]) ? std::max(0, std::min(4, std::atoi(lv_env))) : 4;
        want_drs = (target_level > 0) ? 1 : 0;
    } else if (level < 3) {
        target_level = 0;
        want_drs = 0;
    }

    const bool drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active);
    const bool cooldown_ok = b.drs_sweep_active || b.drs_cooldown_frames == 0u ||
                             (b.monotonic_frame_counter == 0u) ||
                             (b.monotonic_frame_counter - b.drs_last_switch_frame >= b.drs_cooldown_frames);
    if (drs_changed && cooldown_ok) {
        apply_drs_resize_now(b, target_level, want_drs, true);
    } else if (fdm_changed && b.has_fdm && b.device != VK_NULL_HANDLE) {
        end_rendering_if_active(b);
        flush_enc_worker(b);
        if (b.recording_frame) {
            b.vk.pfn_vkEndCommandBuffer(b.frames[b.cur_frame].cmd);
            b.recording_frame = 0;
        }
        b.vk.pfn_vkDeviceWaitIdle(b.device);
        for (uint32_t i = 0; i < DW8_VK_MAX_FRAMES_IN_FLIGHT; ++i) {
            b.vk.pfn_vkResetCommandPool(b.device, b.frames[i].cmd_pool, 0);
            flush_deferred_destroys(b, b.frames[i]);
        }
        create_render_targets(b);
    }
    b.telemetry.fdm_active = (b.has_fdm && b.fdm_requested && b.fdm_map.image != VK_NULL_HANDLE) ? 1 : 0;
}

int dw8_vk_set_drs_level(int level, int bypass_cooldown) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    const int lv = (level < 0) ? 0 : ((level > 4) ? 4 : level);
    const int want_drs = (lv > 0) ? 1 : 0;
    const bool drs_changed = (lv != b.drs_level) || (want_drs != b.telemetry.drs_active);
    if (!drs_changed) return 1;
    const bool cooldown_ok = (bypass_cooldown != 0) || b.drs_sweep_active ||
                             b.drs_cooldown_frames == 0u ||
                             (b.monotonic_frame_counter == 0u) ||
                             (b.monotonic_frame_counter - b.drs_last_switch_frame >= b.drs_cooldown_frames);
    if (!cooldown_ok) return 0;
    apply_drs_resize_now(b, lv, want_drs, true);
    return 1;
}

int dw8_vk_get_drs_level(void) {
    return dw8::vk::backend().drs_level;
}

int dw8_vk_get_thermal_level(void) {
    return dw8::vk::backend().thermal_level;
}

int dw8_vk_get_fdm_requested(void) {
    return dw8::vk::backend().fdm_requested;
}

uint64_t dw8_vk_get_pso_misses(void) {
    return dw8::vk::backend().telemetry.pso_misses;
}

uint64_t dw8_vk_get_vuid_count(void) {
    return dw8::vk::backend().vuid_errors.load(std::memory_order_relaxed);
}

int dw8_vk_get_frame_telemetry(dw8_vk_telemetry_t *out) {
    using namespace dw8::vk;
    if (!out) return 0;
    AdrenoBackend &b = backend();
    std::lock_guard<std::recursive_mutex> lk(b.mtx);
    b.telemetry.out_width = b.out_width;
    b.telemetry.out_height = b.out_height;
    b.telemetry.scene_width = b.scene_width;
    b.telemetry.scene_height = b.scene_height;
    b.telemetry.vuid_errors = b.vuid_errors.load(std::memory_order_relaxed);
    *out = b.telemetry;
    return 1;
}

int dw8_vk_load_prewarm_caches(const char *prewarm_dir) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (!prewarm_dir || !prewarm_dir[0]) return 0;
    fs::path dir(prewarm_dir);

    uint32_t drv_ver = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;

    /* 1. Load driver_version-keyed shaders_v1.dw8spv (frozen v2 16B+64B, dual-keyed by (hash64, options_hash32)) */
    auto check_magic = [](const void *buf, size_t len, uint32_t expected) -> bool {
        if (dw8_validate_magic_u32) {
            uint32_t exp_local = expected;
            return dw8_validate_magic_u32(buf, len, &exp_local) != 0;
        }
        if (!buf || len < sizeof(uint32_t)) return false;
        uint32_t got = 0;
        std::memcpy(&got, buf, sizeof(uint32_t));
        return got == expected;
    };
    const bool strict_spv_opts = spv_strict_options_enabled();
    uint32_t expected_opt_hash32 = 0u;
    (void)make_runtime_spv_options(&expected_opt_hash32);

    fs::path spv_path = dir / "shaders_v1.dw8spv";
    if (fs::is_regular_file(spv_path)) {
        std::ifstream ifs(spv_path, std::ios::binary | std::ios::ate);
        auto sz = static_cast<size_t>(ifs.tellg());
        ifs.seekg(0);
        std::vector<uint8_t> raw(sz);
        ifs.read(reinterpret_cast<char *>(raw.data()), static_cast<std::streamsize>(sz));
        if (sz >= sizeof(dw8_spv_cache_header_t) &&
            check_magic(raw.data(), raw.size(), DW8_SPV_CACHE_MAGIC)) {
            dw8_spv_cache_header_t hdr{};
            std::memcpy(&hdr, raw.data(), sizeof(hdr));
            if (hdr.version == DW8_SPV_CACHE_VERSION &&
                (hdr.driver_version == drv_ver || hdr.driver_version == DW8_VK_DRIVER_VERSION)) {
                size_t tbl_end = sizeof(hdr) + hdr.entry_count * sizeof(dw8_spv_cache_entry_t);
                if (tbl_end <= sz) {
                    const auto *tbl = reinterpret_cast<const dw8_spv_cache_entry_t *>(raw.data() + sizeof(hdr));
                    uint32_t rejected_this_load = 0u;
                    for (uint32_t i = 0; i < hdr.entry_count; ++i) {
                        const auto &te = tbl[i];
                        if (te.spv_word_count < 5u || (te.spv_byte_offset & 3u) != 0u ||
                            te.spv_byte_offset < tbl_end ||
                            te.spv_byte_offset + te.spv_word_count * 4ULL > sz) {
                            b.spv_strict_rejections++;
                            rejected_this_load++;
                            continue;
                        }
                        uint32_t spv_magic = 0u;
                        std::memcpy(&spv_magic, raw.data() + te.spv_byte_offset, sizeof(spv_magic));
                        if (spv_magic != 0x07230203u) {
                            b.spv_strict_rejections++;
                            rejected_this_load++;
                            continue;
                        }
                        if (strict_spv_opts &&
                            (te.options_hash32 == 0u || te.options_hash32 != expected_opt_hash32)) {
                            b.spv_strict_rejections++;
                            rejected_this_load++;
                            if (rejected_this_load <= 4u) {
                                std::fprintf(stderr,
                                             "[vk_adreno] DW8_SPV_STRICT_OPTIONS=1: rejected .dw8spv v2 entry "
                                             "hash=0x%016llX opt_hash=0x%08X (expected 0x%08X); will fallback to JIT\n",
                                             static_cast<unsigned long long>(te.bytecode_hash64),
                                             te.options_hash32, expected_opt_hash32);
                            }
                            continue;
                        }
                        CachedSpvEntry ce;
                        ce.bytecode_hash64 = te.bytecode_hash64;
                        ce.options_hash32 = te.options_hash32;
                        ce.is_ps = te.is_ps;
                        ce.input_mask = te.input_mask;
                        ce.output_mask = te.output_mask;
                        ce.sampler_mask = te.sampler_mask;
                        ce.cube_sampler_mask = te.cube_sampler_mask;
                        ce.vol_sampler_mask = te.vol_sampler_mask;
                        ce.ubo_vec4_count = te.ubo_vec4_count;
                        ce.vs_out_loc_mask = te.vs_out_loc_mask;
                        ce.ps_in_loc_mask = te.ps_in_loc_mask;
                        ce.flags = te.flags;
                        ce.spv.resize(te.spv_word_count);
                        std::memcpy(ce.spv.data(), raw.data() + te.spv_byte_offset, te.spv_word_count * 4u);
                        SpvCacheKey key{ce.bytecode_hash64, ce.options_hash32};
                        auto prev_it = b.prewarm_spv.find(key);
                        if (prev_it != b.prewarm_spv.end()) {
                            ce.module = prev_it->second.module;
                        } else {
                            b.telemetry.prewarm_spv_loaded++;
                        }
                        b.prewarm_spv[key] = std::move(ce);
                    }
                    if (rejected_this_load > 4u) {
                        std::fprintf(stderr,
                                     "[vk_adreno] DW8_SPV_STRICT_OPTIONS=1: rejected %u total stale/tampered .dw8spv v2 entries\n",
                                     rejected_this_load);
                    }
                }
            }
        }
    }

    /* 2. Load VkPipelineCache with 6D .cache.meta fingerprint verification & UUID-flip self-heal */
    (void)load_driver_pipeline_cache_6d(b, prewarm_dir, expected_opt_hash32);

    /* 3. Load PSO manifest (.dw8vk keyed dynamically to driverVersion, frozen 64B "D8V2" PsoKey) */
    char pso_name[64];
    std::snprintf(pso_name, sizeof(pso_name), "pso_manifest_0x%08X.dw8vk", drv_ver);
    fs::path pso_path = dir / pso_name;
    if (!fs::is_regular_file(pso_path)) {
        pso_path = dir / "pso_manifest_0x8034A01F.dw8vk";
    }
    if (fs::is_regular_file(pso_path)) {
        std::ifstream ifs(pso_path, std::ios::binary | std::ios::ate);
        auto sz = static_cast<size_t>(ifs.tellg());
        ifs.seekg(0);
        if (sz >= 12) {
            std::vector<uint8_t> pso_raw(sz);
            ifs.read(reinterpret_cast<char *>(pso_raw.data()), static_cast<std::streamsize>(sz));
            if (check_magic(pso_raw.data(), pso_raw.size(), kPrewarmMagicDw8Vk)) {
                uint32_t hdr[3] = {};
                std::memcpy(hdr, pso_raw.data(), sizeof(hdr));
                if (hdr[1] == drv_ver || hdr[1] == DW8_VK_DRIVER_VERSION) {
                    uint32_t cnt = hdr[2];
                    size_t pos = 12u;
                    if (pos + cnt * sizeof(PsoKey) <= sz) {
                        std::vector<PsoKey> manifest_keys(cnt);
                        if (cnt > 0u) {
                            std::memcpy(manifest_keys.data(), pso_raw.data() + pos, cnt * sizeof(PsoKey));
                        }
                        pos += cnt * sizeof(PsoKey);
                        std::vector<std::vector<VertexAttrDesc>> manifest_attrs(cnt);
                        if (pos + 4u <= sz) {
                            uint32_t vmagic = 0;
                            std::memcpy(&vmagic, pso_raw.data() + pos, 4u);
                            pos += 4u;
                            if (vmagic == 0x52544156u /* "VATR" */) {
                                for (uint32_t k = 0; k < cnt && pos + 4u <= sz; ++k) {
                                    uint32_t acnt = 0;
                                    std::memcpy(&acnt, pso_raw.data() + pos, 4u);
                                    pos += 4u;
                                    if (acnt > 32u) break;
                                    size_t abytes = static_cast<size_t>(acnt) * sizeof(VertexAttrDesc);
                                    if (pos + abytes > sz) break;
                                    if (acnt > 0) {
                                        manifest_attrs[k].resize(acnt);
                                        std::memcpy(manifest_attrs[k].data(), pso_raw.data() + pos, abytes);
                                    }
                                    pos += abytes;
                                }
                            }
                        }
                        for (uint32_t k = 0; k < cnt; ++k) {
                            PsoKey pk = manifest_keys[k];
                            if (hdr[1] == DW8_VK_DRIVER_VERSION && drv_ver != DW8_VK_DRIVER_VERSION &&
                                pk.depth_format == static_cast<uint32_t>(VK_FORMAT_D24_UNORM_S8_UINT) &&
                                b.depth_vk_fmt != VK_FORMAT_D24_UNORM_S8_UINT) {
                                pk.depth_format = static_cast<uint32_t>(b.depth_vk_fmt);
                            }
                            auto &vattrs = manifest_attrs[k];
                            for (size_t ai = 0; ai < vattrs.size(); ++ai) {
                                if (vattrs[ai].stream >= 4u) continue;
                                for (size_t aj = 0; aj < ai; ++aj) {
                                    if (vattrs[aj].stream == vattrs[ai].stream &&
                                        vattrs[aj].offset == vattrs[ai].offset) {
                                        vattrs[ai].stream = 4u;
                                        vattrs[ai].offset = 0u;
                                        vattrs[ai].format = VK_FORMAT_R32G32B32A32_SFLOAT;
                                        vattrs[ai].stride = 0u;
                                        break;
                                    }
                                }
                            }
                            auto pit = b.prewarm_pso_attrs.find(pk);
                            if (pit == b.prewarm_pso_attrs.end()) {
                                b.prewarm_pso_keys.push_back(pk);
                                b.prewarm_pso_attrs[pk] = std::move(vattrs);
                            } else if (pit->second.empty() && !vattrs.empty()) {
                                pit->second = std::move(vattrs);
                            }
                        }
                    }
                }
            }
        }
    }

    /* 4. Load user_learned.dw8vk ("D8V2" 64B PsoKey + CRC32C, with bad-tail truncation recovery) */
    (void)load_user_learned_psos(b, prewarm_dir, expected_opt_hash32, strict_spv_opts);
    return 1;
}

int dw8_vk_save_prewarm_caches(const char *prewarm_dir) {
    using namespace dw8::vk;
    AdrenoBackend &b = backend();
    if (!prewarm_dir || !prewarm_dir[0]) return 0;
    std::error_code ec;
    fs::create_directories(prewarm_dir, ec);
    fs::path dir(prewarm_dir);

    uint32_t drv_ver = b.phys_props.driverVersion ? b.phys_props.driverVersion : DW8_VK_DRIVER_VERSION;

    auto atomic_write_cache = [&](const fs::path &dst, const void *buf, size_t len, uint32_t expected_magic) -> bool {
        if (expected_magic != 0u && dw8_validate_magic_u32) {
            uint32_t exp_local = expected_magic;
            if (!dw8_validate_magic_u32(buf, len, &exp_local)) {
                std::fprintf(stderr, "[vk_adreno] WARN: cache magic check failed for %s (expected 0x%08X)\n",
                             dst.c_str(), expected_magic);
                return false;
            }
        }
        if (!dw8_atomic_write_file) {
            std::fprintf(stderr, "[vk_adreno] WARN: dw8_atomic_write_file unlinked; skipping cache write %s\n",
                         dst.c_str());
            return false;
        }
        int rc = dw8_atomic_write_file(dst.c_str(), buf, len, DW8_ATOMIC_REGENERABLE_CACHE);
        if (rc != 0) {
            std::fprintf(stderr, "[vk_adreno] WARN: dw8_atomic_write_file rc=%d for %s\n", rc, dst.c_str());
            return false;
        }
        return true;
    };

    uint32_t active_opt_hash32 = 0u;
    (void)make_runtime_spv_options(&active_opt_hash32);

    /* Atomically persist driver VkPipelineCache (.cache) + 6D sidecar (.cache.meta) */
    (void)save_driver_pipeline_cache_6d_atomic(b, prewarm_dir, active_opt_hash32);

    /* 1. Persist all prewarm + runtime-translated pure FP32 SPIR-V templates to shaders_v1.dw8spv */
    if (!b.prewarm_spv.empty()) {
        uint32_t fallback_opt_hash32 = active_opt_hash32;
        std::vector<SpvCacheKey> keys;
        keys.reserve(b.prewarm_spv.size());
        for (const auto &kv : b.prewarm_spv) {
            if (!kv.second.spv.empty() && kv.second.options_hash32 != 0u) {
                keys.push_back(kv.first);
            }
        }
        std::sort(keys.begin(), keys.end());
        if (!keys.empty()) {
            const uint32_t spv_drv_ver = drv_ver;
            dw8_spv_cache_header_t hdr{};
            hdr.magic = DW8_SPV_CACHE_MAGIC;
            hdr.version = DW8_SPV_CACHE_VERSION;
            hdr.driver_version = spv_drv_ver;
            hdr.entry_count = static_cast<uint32_t>(keys.size());

            std::vector<dw8_spv_cache_entry_t> tbl(keys.size());
            uint32_t cur_off = static_cast<uint32_t>(sizeof(hdr) + tbl.size() * sizeof(dw8_spv_cache_entry_t));
            for (size_t i = 0; i < keys.size(); ++i) {
                const CachedSpvEntry &ce = b.prewarm_spv.at(keys[i]);
                auto &te = tbl[i];
                std::memset(&te, 0, sizeof(te));
                te.bytecode_hash64 = ce.bytecode_hash64;
                te.options_hash32 = ce.options_hash32 ? ce.options_hash32 : fallback_opt_hash32;
                te.is_ps = ce.is_ps;
                te.input_mask = ce.input_mask;
                te.output_mask = ce.output_mask;
                te.sampler_mask = ce.sampler_mask;
                te.cube_sampler_mask = ce.cube_sampler_mask;
                te.vol_sampler_mask = ce.vol_sampler_mask;
                te.ubo_vec4_count = ce.ubo_vec4_count;
                te.vs_out_loc_mask = ce.vs_out_loc_mask;
                te.ps_in_loc_mask = ce.ps_in_loc_mask;
                te.flags = ce.flags;
                te.spv_byte_offset = cur_off;
                te.spv_word_count = static_cast<uint32_t>(ce.spv.size());
                cur_off += te.spv_word_count * 4u;
            }
            std::vector<uint8_t> spv_buf;
            spv_buf.reserve(cur_off);
            auto append_bytes = [&](const void *p, size_t n) {
                const uint8_t *bp = static_cast<const uint8_t *>(p);
                spv_buf.insert(spv_buf.end(), bp, bp + n);
            };
            append_bytes(&hdr, sizeof(hdr));
            append_bytes(tbl.data(), tbl.size() * sizeof(dw8_spv_cache_entry_t));
            for (const SpvCacheKey &k : keys) {
                const CachedSpvEntry &ce = b.prewarm_spv.at(k);
                append_bytes(ce.spv.data(), ce.spv.size() * 4u);
            }
            (void)atomic_write_cache(dir / "shaders_v1.dw8spv", spv_buf.data(), spv_buf.size(),
                                     DW8_SPV_CACHE_MAGIC);
        }
    }

    /* 2. Merge loaded manifest PSOs with runtime PSOs and write driver-keyed manifest(s) */
    std::unordered_map<PsoKey, std::vector<VertexAttrDesc>, PsoKeyHash> merged_attrs;
    for (const PsoKey &pk : b.prewarm_pso_keys) {
        auto ait = b.prewarm_pso_attrs.find(pk);
        if (ait != b.prewarm_pso_attrs.end()) {
            merged_attrs[pk] = ait->second;
        }
    }
    for (const auto &kv : b.learned_pso_attrs) {
        auto mit = merged_attrs.find(kv.first);
        if (mit == merged_attrs.end() || (mit->second.empty() && !kv.second.empty())) {
            merged_attrs[kv.first] = kv.second;
        }
    }
    for (const auto &kv : b.pso_cache) {
        auto ait = b.pso_attrs.find(kv.first);
        if (ait != b.pso_attrs.end()) {
            merged_attrs[kv.first] = ait->second;
        } else if (merged_attrs.find(kv.first) == merged_attrs.end()) {
            merged_attrs[kv.first] = {};
        }
    }

    auto write_manifest = [&](uint32_t target_drv_ver,
                              const std::unordered_map<PsoKey, std::vector<VertexAttrDesc>, PsoKeyHash> &entries) {
        if (entries.empty()) return;
        char pso_name[64];
        std::snprintf(pso_name, sizeof(pso_name), "pso_manifest_0x%08X.dw8vk", target_drv_ver);
        std::vector<uint8_t> pso_buf;
        auto append_bytes = [&](const void *p, size_t n) {
            const uint8_t *bp = static_cast<const uint8_t *>(p);
            pso_buf.insert(pso_buf.end(), bp, bp + n);
        };
        uint32_t hdr[3] = {kPrewarmMagicDw8Vk, target_drv_ver, static_cast<uint32_t>(entries.size())};
        append_bytes(hdr, sizeof(hdr));
        for (const auto &kv : entries) {
            append_bytes(&kv.first, sizeof(PsoKey));
        }
        uint32_t vmagic = 0x52544156u; /* "VATR" */
        append_bytes(&vmagic, 4u);
        for (const auto &kv : entries) {
            uint32_t acnt = static_cast<uint32_t>(kv.second.size());
            append_bytes(&acnt, 4u);
            if (acnt > 0) {
                append_bytes(kv.second.data(), acnt * sizeof(VertexAttrDesc));
            }
        }
        (void)atomic_write_cache(dir / pso_name, pso_buf.data(), pso_buf.size(), kPrewarmMagicDw8Vk);
    };

    write_manifest(drv_ver, merged_attrs);
    return 1;
}

} /* extern "C" */
