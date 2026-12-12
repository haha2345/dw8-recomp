// android/app/src/main/cpp/adreno_driver.h
//
// Rootless Mesa Turnip Vulkan driver loader for Retroid Pocket 6
// (Qualcomm Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) built on bylaws/libadrenotools.
#pragma once

#include <string>

namespace dw8::android {

struct AdrenoPackageMeta {
    std::string name;
    std::string driver_version;
    std::string library_name;
    std::string vendor;
    int min_api = 27;
};

struct AdrenoDriverConfig {
    // Must point to applicationInfo.nativeLibraryDir (where libmain_hook.so / libhook_impl.so live).
    std::string hook_lib_dir;
    // Must point to app-private internal filesDir (NOT external/sdcard storage; SELinux execve/dlopen).
    std::string internal_data_dir;
    // Writable app cache directory for DXVK state cache and Mesa shader cache.
    std::string cache_dir;

    // Path to an AdrenoTools .zip / .adrenotools.zip package (e.g., Turnip_v26.0.0_R8.zip).
    // If non-empty and use_custom_driver == true, its meta.json + Vulkan .so are extracted into
    // <internal_data_dir>/turnip_driver/.
    std::string driver_zip_path;

    // Optional pre-extracted directory (inside internal storage) and .so filename.
    // Used when driver_zip_path is empty.
    std::string custom_driver_dir;
    std::string custom_driver_name;

    bool use_custom_driver = true;
    // 0 = Auto (ADPF dynamic), 1 = Balanced (battery/quiet fan), 2 = Max Turbo (KGSL locked)
    int gpu_power_mode = 0;

    // Adreno 740 / Turnip / DXVK runtime environment tuning
    std::string tu_debug;         // TU_DEBUG (e.g. "", "gmem", "sysmem", "noconform")
    std::string fd_dev_features;  // FD_DEV_FEATURES (optional Freedreno feature override)
    std::string dxvk_hud;         // DXVK_HUD (e.g. "", "fps,frametimes,gpuload")
};

struct AdrenoDriverState {
    void *vulkan_handle = nullptr;
    void *vk_get_instance_proc_addr = nullptr;
    bool using_turnip = false;
    bool turbo_enabled = false;
    AdrenoPackageMeta meta;
    std::string extracted_dir;
    std::string last_error;
};

// Extracts an AdrenoTools .zip archive (meta.json + libvulkan_freedreno.so / vulkan.ad07xx.so)
// into dest_dir using NDK zlib, setting 0755 permissions on the extracted shared library.
bool ExtractAdrenoToolsZip(const std::string &zip_path,
                           const std::string &dest_dir,
                           AdrenoPackageMeta *out_meta,
                           std::string *out_error);

// Applies Retroid Pocket 6 / Adreno 740 Turnip and DXVK environment variables.
void ApplyAdreno740Environment(const AdrenoDriverConfig &cfg);

// Loads Mesa Turnip via adrenotools_open_libvulkan (with automatic fallback to system libvulkan.so
// if use_custom_driver is false or custom load fails) and returns the dlopen Vulkan handle.
bool LoadAdrenoVulkanDriver(const AdrenoDriverConfig &cfg, AdrenoDriverState *out_state);

// Unloads the active Vulkan handle and disables turbo clocks if enabled.
void UnloadAdrenoVulkanDriver(AdrenoDriverState *state);

// Dynamically toggles Adreno KGSL turbo clocks (e.g. drop turbo on pause/background).
void SetGpuTurboEnabled(bool enabled);

// Marks that DXVK has initialized a Vulkan instance in this process so we do not dlclose().
void MarkVulkanInUseByDxvk(void);

// Global accessor for the active Vulkan dlopen handle and vkGetInstanceProcAddr
// (consumed by dxvk-native's Android Vulkan loader bridge).
void *GetActiveVulkanHandle();
void *GetActiveVkGetInstanceProcAddr();
const AdrenoDriverState &GetActiveDriverState();

}  // namespace dw8::android

// C-linkage symbols exported from libdw8recomp.so for dynamic lookup via
// dlsym(RTLD_DEFAULT, ...) from libdxvk_d3d9.so (Turnip/libadrenotools bridge).
extern "C" {
void *dw8_android_get_vk_instance_proc_addr(void);
void *dw8_android_get_vulkan_handle(void);
int   dw8_android_is_using_turnip(void);
}
