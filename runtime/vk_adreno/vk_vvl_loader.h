#pragma once

#include <vulkan/vulkan.h>

namespace dw8::vk {

/* When DW8_VK_VALIDATION=1 on Android and the system loader does not enumerate
 * VK_LAYER_KHRONOS_validation, dlopen the bundled libVkLayer_khronos_validation.so
 * from the APK's nativeLibraryDir and chain it via Khronos Loader-Layer Interface v2.
 * Isolated to our VkInstance/VkDevice only (zero HWUI RenderThread interference, zero
 * Android global settings pollution). */
PFN_vkGetInstanceProcAddr wrap_gipa_with_bundled_vvl(PFN_vkGetInstanceProcAddr sys_gipa);

}  // namespace dw8::vk
