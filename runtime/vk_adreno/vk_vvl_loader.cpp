#include "vk_vvl_loader.h"

#ifdef __ANDROID__

#include <android/log.h>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <vulkan/vk_layer.h>

#define VVL_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "DW8Vk", __VA_ARGS__)
#define VVL_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "DW8Vk", __VA_ARGS__)

namespace dw8::vk {
namespace {

constexpr const char *kVvlLayerName = "VK_LAYER_KHRONOS_validation";

struct VvlChainState {
    std::mutex mtx;
    bool attempted = false;
    bool active = false;

    PFN_vkGetInstanceProcAddr sys_gipa = nullptr;
    PFN_vkCreateInstance sys_create_instance = nullptr;
    PFN_vkEnumerateInstanceLayerProperties sys_enum_layers = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties sys_enum_exts = nullptr;
    PFN_vkGetDeviceProcAddr sys_gdpa = nullptr;

    void *layer_lib = nullptr;
    PFN_vkGetInstanceProcAddr layer_gipa = nullptr;
    PFN_vkGetDeviceProcAddr layer_gdpa = nullptr;
    PFN_GetPhysicalDeviceProcAddr layer_gpdpa = nullptr;
    PFN_vkEnumerateInstanceLayerProperties layer_enum_layers = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties layer_enum_exts = nullptr;

    VkInstance last_vvl_inst = VK_NULL_HANDLE;
    std::unordered_set<VkInstance> vvl_instances;
    std::unordered_map<VkPhysicalDevice, VkInstance> phys_to_inst;
};

VvlChainState g_vvl;

bool env_wants_vvl() {
    const char *v = std::getenv("DW8_VK_VALIDATION");
    return (v && v[0] && std::strcmp(v, "0") != 0);
}

VKAPI_ATTR VkResult VKAPI_CALL noop_set_inst_data(VkInstance, void *) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL noop_set_dev_data(VkDevice, void *) {
    return VK_SUCCESS;
}

/* Strip leading loader-internal create-info structs before handing off to /system/lib64/libvulkan.so */
const void *strip_loader_pnext(const void *pnext, VkStructureType skip_type) {
    const auto *hdr = static_cast<const VkBaseInStructure *>(pnext);
    while (hdr && hdr->sType == skip_type) {
        hdr = hdr->pNext;
    }
    return hdr;
}

bool sys_supports_inst_ext(const char *name) {
    if (!g_vvl.sys_enum_exts || !name) return false;
    uint32_t cnt = 0;
    if (g_vvl.sys_enum_exts(nullptr, &cnt, nullptr) != VK_SUCCESS || cnt == 0) return false;
    std::vector<VkExtensionProperties> eps(cnt);
    if (g_vvl.sys_enum_exts(nullptr, &cnt, eps.data()) != VK_SUCCESS) return false;
    for (const auto &ep : eps) {
        if (std::strcmp(ep.extensionName, name) == 0) return true;
    }
    return false;
}

VKAPI_ATTR VkResult VKAPI_CALL down_create_instance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    if (!g_vvl.sys_create_instance || !pCreateInfo || !pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkInstanceCreateInfo ci = *pCreateInfo;
    ci.pNext = strip_loader_pnext(ci.pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);

    std::vector<const char *> layers;
    for (uint32_t i = 0; i < ci.enabledLayerCount; ++i) {
        if (ci.ppEnabledLayerNames[i] && std::strcmp(ci.ppEnabledLayerNames[i], kVvlLayerName) != 0) {
            layers.push_back(ci.ppEnabledLayerNames[i]);
        }
    }
    ci.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    std::vector<const char *> exts;
    for (uint32_t i = 0; i < ci.enabledExtensionCount; ++i) {
        const char *en = ci.ppEnabledExtensionNames[i];
        if (en && sys_supports_inst_ext(en)) {
            exts.push_back(en);
        }
    }
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.empty() ? nullptr : exts.data();

    VkResult rc = g_vvl.sys_create_instance(&ci, pAllocator, pInstance);
    if (rc == VK_SUCCESS && *pInstance != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        g_vvl.last_vvl_inst = *pInstance;
        g_vvl.sys_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            g_vvl.sys_gipa(*pInstance, "vkGetDeviceProcAddr"));
    }
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL down_enum_phys_devs(
    VkInstance instance,
    uint32_t *pPhysicalDeviceCount,
    VkPhysicalDevice *pPhysicalDevices) {
    auto fn = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        g_vvl.sys_gipa(instance, "vkEnumeratePhysicalDevices"));
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult rc = fn(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if ((rc == VK_SUCCESS || rc == VK_INCOMPLETE) && pPhysicalDevices && pPhysicalDeviceCount) {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i) {
            g_vvl.phys_to_inst[pPhysicalDevices[i]] = instance;
        }
    }
    return rc;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL down_gdpa(VkDevice device, const char *pName) {
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        gdpa = g_vvl.sys_gdpa;
    }
    if (!gdpa) return nullptr;
    return gdpa(device, pName);
}

VKAPI_ATTR VkResult VKAPI_CALL down_create_device(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    VkInstance inst = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        auto it = g_vvl.phys_to_inst.find(physicalDevice);
        inst = (it != g_vvl.phys_to_inst.end()) ? it->second : g_vvl.last_vvl_inst;
    }
    auto fn = reinterpret_cast<PFN_vkCreateDevice>(g_vvl.sys_gipa(inst, "vkCreateDevice"));
    if (!fn || !pCreateInfo) return VK_ERROR_INITIALIZATION_FAILED;

    VkDeviceCreateInfo dci = *pCreateInfo;
    dci.pNext = strip_loader_pnext(dci.pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);

    std::vector<const char *> layers;
    for (uint32_t i = 0; i < dci.enabledLayerCount; ++i) {
        if (dci.ppEnabledLayerNames[i] && std::strcmp(dci.ppEnabledLayerNames[i], kVvlLayerName) != 0) {
            layers.push_back(dci.ppEnabledLayerNames[i]);
        }
    }
    dci.enabledLayerCount = static_cast<uint32_t>(layers.size());
    dci.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    return fn(physicalDevice, &dci, pAllocator, pDevice);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL down_gpdpa(VkInstance instance, const char *pName) {
    return g_vvl.sys_gipa(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL down_gipa(VkInstance instance, const char *pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&down_gipa);
    }
    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&down_create_instance);
    }
    if (std::strcmp(pName, "vkEnumeratePhysicalDevices") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&down_enum_phys_devs);
    }
    if (std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&down_create_device);
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&down_gdpa);
    }
    return g_vvl.sys_gipa(instance, pName);
}

bool is_vvl_instance(VkInstance inst) {
    std::lock_guard<std::mutex> lk(g_vvl.mtx);
    return g_vvl.vvl_instances.find(inst) != g_vvl.vvl_instances.end();
}

VKAPI_ATTR VkResult VKAPI_CALL vvl_chained_enum_layers(
    uint32_t *pPropertyCount,
    VkLayerProperties *pProperties) {
    if (!pPropertyCount) return VK_ERROR_VALIDATION_FAILED_EXT;
    std::vector<VkLayerProperties> merged;
    if (g_vvl.sys_enum_layers) {
        uint32_t sc = 0;
        if (g_vvl.sys_enum_layers(&sc, nullptr) == VK_SUCCESS && sc > 0) {
            merged.resize(sc);
            g_vvl.sys_enum_layers(&sc, merged.data());
            merged.resize(sc);
        }
    }
    bool have_vvl = false;
    for (const auto &lp : merged) {
        if (std::strcmp(lp.layerName, kVvlLayerName) == 0) {
            have_vvl = true;
            break;
        }
    }
    if (!have_vvl && g_vvl.layer_enum_layers) {
        uint32_t lc = 0;
        if (g_vvl.layer_enum_layers(&lc, nullptr) == VK_SUCCESS && lc > 0) {
            std::vector<VkLayerProperties> lps(lc);
            if (g_vvl.layer_enum_layers(&lc, lps.data()) == VK_SUCCESS) {
                for (const auto &lp : lps) {
                    if (std::strcmp(lp.layerName, kVvlLayerName) == 0) {
                        merged.push_back(lp);
                        break;
                    }
                }
            }
        }
    }
    if (!pProperties) {
        *pPropertyCount = static_cast<uint32_t>(merged.size());
        return VK_SUCCESS;
    }
    const uint32_t copy_cnt = (*pPropertyCount < merged.size())
                                  ? *pPropertyCount
                                  : static_cast<uint32_t>(merged.size());
    for (uint32_t i = 0; i < copy_cnt; ++i) {
        pProperties[i] = merged[i];
    }
    const bool incomplete = (copy_cnt < merged.size());
    *pPropertyCount = copy_cnt;
    return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vvl_chained_enum_exts(
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    if (pLayerName && std::strcmp(pLayerName, kVvlLayerName) == 0) {
        if (g_vvl.layer_enum_exts) {
            return g_vvl.layer_enum_exts(pLayerName, pPropertyCount, pProperties);
        }
        if (pPropertyCount) *pPropertyCount = 0;
        return VK_SUCCESS;
    }
    if (g_vvl.sys_enum_exts) {
        return g_vvl.sys_enum_exts(pLayerName, pPropertyCount, pProperties);
    }
    if (pPropertyCount) *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vvl_chained_create_instance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    if (!pCreateInfo || !pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    bool wants_vvl = false;
    for (uint32_t i = 0; i < pCreateInfo->enabledLayerCount; ++i) {
        if (pCreateInfo->ppEnabledLayerNames[i] &&
            std::strcmp(pCreateInfo->ppEnabledLayerNames[i], kVvlLayerName) == 0) {
            wants_vvl = true;
            break;
        }
    }
    if (!wants_vvl || !g_vvl.layer_gipa) {
        return g_vvl.sys_create_instance(pCreateInfo, pAllocator, pInstance);
    }

    auto layer_ci_fn = reinterpret_cast<PFN_vkCreateInstance>(
        g_vvl.layer_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!layer_ci_fn) {
        VVL_LOGW("Bundled VVL missing vkCreateInstance; falling back to system loader");
        return down_create_instance(pCreateInfo, pAllocator, pInstance);
    }

    VkLayerInstanceLink link{};
    link.pNext = nullptr;
    link.pfnNextGetInstanceProcAddr = &down_gipa;
    link.pfnNextGetPhysicalDeviceProcAddr = &down_gpdpa;

    VkLayerInstanceCreateInfo data_cb{};
    data_cb.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    data_cb.pNext = pCreateInfo->pNext;
    data_cb.function = VK_LOADER_DATA_CALLBACK;
    data_cb.u.pfnSetInstanceLoaderData = &noop_set_inst_data;

    VkLayerInstanceCreateInfo link_info{};
    link_info.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    link_info.pNext = &data_cb;
    link_info.function = VK_LAYER_LINK_INFO;
    link_info.u.pLayerInfo = &link;

    VkInstanceCreateInfo ci = *pCreateInfo;
    ci.pNext = &link_info;

    VkResult rc = layer_ci_fn(&ci, pAllocator, pInstance);
    if (rc == VK_SUCCESS && *pInstance != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        g_vvl.vvl_instances.insert(*pInstance);
        g_vvl.last_vvl_inst = *pInstance;
        VVL_LOGI("In-process Khronos VVL attached to VkInstance=%p (isolated from HWUI)",
                 reinterpret_cast<void *>(*pInstance));
    } else {
        VVL_LOGW("Bundled VVL vkCreateInstance failed (rc=%d)", static_cast<int>(rc));
    }
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vvl_chained_enum_phys_devs(
    VkInstance instance,
    uint32_t *pPhysicalDeviceCount,
    VkPhysicalDevice *pPhysicalDevices) {
    auto fn = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        g_vvl.layer_gipa(instance, "vkEnumeratePhysicalDevices"));
    if (!fn) return down_enum_phys_devs(instance, pPhysicalDeviceCount, pPhysicalDevices);
    VkResult rc = fn(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if ((rc == VK_SUCCESS || rc == VK_INCOMPLETE) && pPhysicalDevices && pPhysicalDeviceCount) {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i) {
            g_vvl.phys_to_inst[pPhysicalDevices[i]] = instance;
        }
    }
    return rc;
}

VKAPI_ATTR void VKAPI_CALL vvl_chained_destroy_instance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator) {
    auto fn = reinterpret_cast<PFN_vkDestroyInstance>(
        g_vvl.layer_gipa(instance, "vkDestroyInstance"));
    if (fn) fn(instance, pAllocator);
    std::lock_guard<std::mutex> lk(g_vvl.mtx);
    g_vvl.vvl_instances.erase(instance);
    if (g_vvl.last_vvl_inst == instance) g_vvl.last_vvl_inst = VK_NULL_HANDLE;
    for (auto it = g_vvl.phys_to_inst.begin(); it != g_vvl.phys_to_inst.end(); ) {
        if (it->second == instance) it = g_vvl.phys_to_inst.erase(it);
        else ++it;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vvl_chained_create_device(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    VkInstance inst = VK_NULL_HANDLE;
    bool use_vvl = false;
    {
        std::lock_guard<std::mutex> lk(g_vvl.mtx);
        auto it = g_vvl.phys_to_inst.find(physicalDevice);
        inst = (it != g_vvl.phys_to_inst.end()) ? it->second : g_vvl.last_vvl_inst;
        use_vvl = (inst != VK_NULL_HANDLE &&
                   g_vvl.vvl_instances.find(inst) != g_vvl.vvl_instances.end());
    }
    if (!use_vvl || !g_vvl.layer_gipa) {
        return down_create_device(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    auto layer_cd_fn = reinterpret_cast<PFN_vkCreateDevice>(
        g_vvl.layer_gipa(inst, "vkCreateDevice"));
    if (!layer_cd_fn) {
        return down_create_device(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }

    VkLayerDeviceLink link{};
    link.pNext = nullptr;
    link.pfnNextGetInstanceProcAddr = &down_gipa;
    link.pfnNextGetDeviceProcAddr = &down_gdpa;

    VkLayerDeviceCreateInfo data_cb{};
    data_cb.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    data_cb.pNext = pCreateInfo->pNext;
    data_cb.function = VK_LOADER_DATA_CALLBACK;
    data_cb.u.pfnSetDeviceLoaderData = &noop_set_dev_data;

    VkLayerDeviceCreateInfo link_info{};
    link_info.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    link_info.pNext = &data_cb;
    link_info.function = VK_LAYER_LINK_INFO;
    link_info.u.pLayerInfo = &link;

    VkDeviceCreateInfo dci = *pCreateInfo;
    dci.pNext = &link_info;

    VkResult rc = layer_cd_fn(physicalDevice, &dci, pAllocator, pDevice);
    if (rc == VK_SUCCESS && pDevice && *pDevice != VK_NULL_HANDLE) {
        VVL_LOGI("In-process Khronos VVL attached to VkDevice=%p",
                 reinterpret_cast<void *>(*pDevice));
    }
    return rc;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vvl_chained_gdpa(VkDevice device, const char *pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_gdpa);
    }
    if (g_vvl.layer_gdpa) {
        PFN_vkVoidFunction fn = g_vvl.layer_gdpa(device, pName);
        if (fn) return fn;
    }
    return down_gdpa(device, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vvl_chained_gipa(VkInstance instance, const char *pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_gipa);
    }
    if (std::strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_enum_layers);
    }
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_enum_exts);
    }
    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_create_instance);
    }
    if (instance != VK_NULL_HANDLE && is_vvl_instance(instance)) {
        if (std::strcmp(pName, "vkEnumeratePhysicalDevices") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_enum_phys_devs);
        }
        if (std::strcmp(pName, "vkCreateDevice") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_create_device);
        }
        if (std::strcmp(pName, "vkDestroyInstance") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_destroy_instance);
        }
        if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vvl_chained_gdpa);
        }
        if (g_vvl.layer_gipa) {
            PFN_vkVoidFunction fn = g_vvl.layer_gipa(instance, pName);
            if (fn) return fn;
        }
    }
    return g_vvl.sys_gipa ? g_vvl.sys_gipa(instance, pName) : nullptr;
}

bool sys_already_exposes_vvl(PFN_vkEnumerateInstanceLayerProperties enum_fn) {
    if (!enum_fn) return false;
    uint32_t cnt = 0;
    if (enum_fn(&cnt, nullptr) != VK_SUCCESS || cnt == 0) return false;
    std::vector<VkLayerProperties> lps(cnt);
    if (enum_fn(&cnt, lps.data()) != VK_SUCCESS) return false;
    for (const auto &lp : lps) {
        if (std::strcmp(lp.layerName, kVvlLayerName) == 0) return true;
    }
    return false;
}

}  // namespace

PFN_vkGetInstanceProcAddr wrap_gipa_with_bundled_vvl(PFN_vkGetInstanceProcAddr sys_gipa) {
    if (!sys_gipa || sys_gipa == &vvl_chained_gipa) return sys_gipa;
    if (!env_wants_vvl()) return sys_gipa;

    std::lock_guard<std::mutex> lk(g_vvl.mtx);
    if (g_vvl.active) return &vvl_chained_gipa;

    auto sys_enum_l = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        sys_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
    if (sys_already_exposes_vvl(sys_enum_l)) {
        VVL_LOGI("System loader already exposes %s; using system chain", kVvlLayerName);
        return sys_gipa;
    }

    if (g_vvl.attempted) return sys_gipa;
    g_vvl.attempted = true;

    void *lib = dlopen("libVkLayer_khronos_validation.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        VVL_LOGW("Bundled libVkLayer_khronos_validation.so not present (%s); running without VVL",
                 dlerror() ? dlerror() : "dlopen failed");
        return sys_gipa;
    }

    PFN_vkGetInstanceProcAddr lgipa = nullptr;
    PFN_vkGetDeviceProcAddr lgdpa = nullptr;
    PFN_GetPhysicalDeviceProcAddr lgpdpa = nullptr;

    auto neg = reinterpret_cast<PFN_vkNegotiateLoaderLayerInterfaceVersion>(
        dlsym(lib, "vkNegotiateLoaderLayerInterfaceVersion"));
    if (neg) {
        VkNegotiateLayerInterface ni{};
        ni.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
        ni.loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
        VkResult nrc = neg(&ni);
        if (nrc == VK_SUCCESS) {
            lgipa = ni.pfnGetInstanceProcAddr;
            lgdpa = ni.pfnGetDeviceProcAddr;
            lgpdpa = ni.pfnGetPhysicalDeviceProcAddr;
        }
    }
    if (!lgipa) lgipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!lgdpa) lgdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(lib, "vkGetDeviceProcAddr"));
    auto lenum_l = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        dlsym(lib, "vkEnumerateInstanceLayerProperties"));
    auto lenum_e = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        dlsym(lib, "vkEnumerateInstanceExtensionProperties"));

    if (!lgipa || !lgdpa || !lenum_l || !lenum_e) {
        VVL_LOGW("Bundled VVL missing required loader-layer exports; falling back");
        dlclose(lib);
        return sys_gipa;
    }

    g_vvl.sys_gipa = sys_gipa;
    g_vvl.sys_create_instance = reinterpret_cast<PFN_vkCreateInstance>(
        sys_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    g_vvl.sys_enum_layers = sys_enum_l;
    g_vvl.sys_enum_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        sys_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));

    g_vvl.layer_lib = lib;
    g_vvl.layer_gipa = lgipa;
    g_vvl.layer_gdpa = lgdpa;
    g_vvl.layer_gpdpa = lgpdpa;
    g_vvl.layer_enum_layers = lenum_l;
    g_vvl.layer_enum_exts = lenum_e;
    g_vvl.active = true;

    VVL_LOGI("Loaded bundled libVkLayer_khronos_validation.so via in-process Loader-Layer v2 chain");
    return &vvl_chained_gipa;
}

}  // namespace dw8::vk

#else

namespace dw8::vk {
PFN_vkGetInstanceProcAddr wrap_gipa_with_bundled_vvl(PFN_vkGetInstanceProcAddr sys_gipa) {
    return sys_gipa;
}
}  // namespace dw8::vk

#endif
