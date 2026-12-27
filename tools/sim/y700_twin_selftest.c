/*
 * tools/sim/y700_twin_selftest.c
 *
 * M0 verification suite for runtime/hooks/ (Clean Hook + _orig fallback)
 * and the 4-Layer Y700 Offline Digital Twin (runtime/sim/ + Lavapipe +
 * VK_LAYER_KHRONOS_validation).
 */
#define _POSIX_C_SOURCE 200809L

#include "../../runtime/core/mem.h"
#include "../../runtime/hooks/dw8_hooks.h"
#include "../../runtime/sim/y700_sim.h"
#ifdef DW8_HAVE_Y700_TELEMETRY
#include "../../runtime/sched/dw8_telemetry.h"
#endif

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define T_ASSERT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s\n", (msg)); \
        return 1; \
    } else { \
        printf("[PASS] %s\n", (msg)); \
    } \
} while (0)

/* ---- Clean Hook + weak _orig fallback test targets ---- */
static int g_hook_calls = 0;
static int g_orig_calls = 0;

DW8_WEAK_ORIG void L_00401500_orig(CPU *c) {
    (void)c;
    ++g_orig_calls;
}

static void hook_00401500(CPU *c) {
    (void)c;
    ++g_hook_calls;
}

/* ---- Layer 4 lifecycle mock ---- */
typedef struct {
    int surface_alive;
    int paused;
    uint32_t recoveries;
} mock_lc_state_t;

static int mock_lifecycle_cb(dw8_y700_lifecycle_event_t ev, void *user_data) {
    mock_lc_state_t *st = (mock_lc_state_t *)user_data;
    switch (ev) {
        case DW8_SIM_LC_CREATE:
        case DW8_SIM_LC_START:
            return 0;
        case DW8_SIM_LC_RESUME:
            st->paused = 0;
            return 0;
        case DW8_SIM_LC_PAUSE:
            st->paused = 1;
            return 0;
        case DW8_SIM_LC_SURFACE_CREATED:
            st->surface_alive = 1;
            return 0;
        case DW8_SIM_LC_SURFACE_DESTROYED:
            st->surface_alive = 0;
            return 0;
        case DW8_SIM_LC_DEVICE_LOST:
            return 0;
        case DW8_SIM_LC_HOT_RECOVER:
            ++st->recoveries;
            return 0;
        case DW8_SIM_LC_DESTROY:
            return 0;
    }
    return -1;
}

/* ---- Optional Vulkan Lavapipe + Validation Layers Layer-2 check ---- */
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef int32_t  VkResult;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef void *VkDebugUtilsMessengerEXT;

typedef struct {
    uint32_t sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} MinVkApplicationInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    const MinVkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} MinVkInstanceCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t messageSeverity;
    uint32_t messageType;
    void (*pfnUserCallback)(uint32_t, uint32_t, const void *, void *);
    void *pUserData;
} MinVkDebugUtilsMessengerCreateInfoEXT;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float *pQueuePriorities;
} MinVkDeviceQueueCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const MinVkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} MinVkDeviceCreateInfo;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} MinVkExtensionProperties;

typedef struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits[504];
    uint8_t sparseProperties[20];
} MinVkPhysicalDeviceProperties;

static uint32_t g_vuid_errors = 0;

static void vk_debug_cb(uint32_t severity, uint32_t type, const void *cb_data, void *user) {
    (void)type;
    (void)user;
    /* VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT = 0x1000 */
    if ((severity & 0x1000u) != 0u) {
        ++g_vuid_errors;
        const char *const *msg_ptr = (const char *const *)((const uint8_t *)cb_data + 32);
        fprintf(stderr, "[VK VALIDATION ERROR] %s\n", (cb_data && *msg_ptr) ? *msg_ptr : "(unknown)");
    }
}

static int run_lavapipe_validation_check(void) {
    void *vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!vk) {
        fprintf(stderr, "[FAIL] dlopen(libvulkan.so.1) failed: %s\n", dlerror());
        return 1;
    }
    typedef void *(*PfnGipa)(VkInstance, const char *);
    PfnGipa gipa = (PfnGipa)dlsym(vk, "vkGetInstanceProcAddr");
    if (!gipa) {
        dlclose(vk);
        return 1;
    }

    typedef VkResult (*PfnCreateInst)(const MinVkInstanceCreateInfo *, const void *, VkInstance *);
    PfnCreateInst create_inst = (PfnCreateInst)gipa(NULL, "vkCreateInstance");
    if (!create_inst) {
        dlclose(vk);
        return 1;
    }

    const char *layers[] = { "VK_LAYER_KHRONOS_validation" };
    const char *inst_exts[] = { "VK_EXT_debug_utils" };
    MinVkApplicationInfo app = { 0, NULL, "y700_twin_selftest", 1, "dw8", 1, (1u << 22) | (3u << 12) };
    MinVkInstanceCreateInfo ici = { 1, NULL, 0, &app, 1, layers, 1, inst_exts };

    VkInstance inst = NULL;
    VkResult vr = create_inst(&ici, NULL, &inst);
    if (vr != 0 || !inst) {
        fprintf(stderr, "[FAIL] vkCreateInstance with VK_LAYER_KHRONOS_validation failed: %d\n", vr);
        dlclose(vk);
        return 1;
    }
    printf("[PASS] Lavapipe + VK_LAYER_KHRONOS_validation VkInstance created\n");

    typedef VkResult (*PfnCreateDbg)(VkInstance, const MinVkDebugUtilsMessengerCreateInfoEXT *, const void *, VkDebugUtilsMessengerEXT *);
    typedef void (*PfnDestroyDbg)(VkInstance, VkDebugUtilsMessengerEXT, const void *);
    typedef void (*PfnDestroyInst)(VkInstance, const void *);
    typedef VkResult (*PfnEnumPhys)(VkInstance, uint32_t *, VkPhysicalDevice *);
    typedef void (*PfnGetProps)(VkPhysicalDevice, MinVkPhysicalDeviceProperties *);
    typedef VkResult (*PfnEnumDevExt)(VkPhysicalDevice, const char *, uint32_t *, MinVkExtensionProperties *);
    typedef VkResult (*PfnCreateDev)(VkPhysicalDevice, const MinVkDeviceCreateInfo *, const void *, VkDevice *);
    typedef void (*PfnDestroyDev)(VkDevice, const void *);

    PfnCreateDbg create_dbg = (PfnCreateDbg)gipa(inst, "vkCreateDebugUtilsMessengerEXT");
    PfnDestroyDbg destroy_dbg = (PfnDestroyDbg)gipa(inst, "vkDestroyDebugUtilsMessengerEXT");
    PfnDestroyInst destroy_inst = (PfnDestroyInst)gipa(inst, "vkDestroyInstance");
    PfnEnumPhys enum_phys = (PfnEnumPhys)gipa(inst, "vkEnumeratePhysicalDevices");
    PfnGetProps get_props = (PfnGetProps)gipa(inst, "vkGetPhysicalDeviceProperties");
    PfnEnumDevExt enum_dev_ext = (PfnEnumDevExt)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PfnCreateDev create_dev = (PfnCreateDev)gipa(inst, "vkCreateDevice");
    PfnDestroyDev destroy_dev = (PfnDestroyDev)gipa(inst, "vkDestroyDevice");

    VkDebugUtilsMessengerEXT dbg = NULL;
    if (create_dbg) {
        MinVkDebugUtilsMessengerCreateInfoEXT dci = { 1000128004u, NULL, 0, 0x1000u | 0x100u, 0x7u, vk_debug_cb, NULL };
        create_dbg(inst, &dci, NULL, &dbg);
    }

    uint32_t pcnt = 0;
    enum_phys(inst, &pcnt, NULL);
    if (pcnt == 0) {
        fprintf(stderr, "[FAIL] No Vulkan physical devices found (Lavapipe ICD missing?)\n");
        if (dbg && destroy_dbg) destroy_dbg(inst, dbg, NULL);
        destroy_inst(inst, NULL);
        dlclose(vk);
        return 1;
    }

    VkPhysicalDevice phys[8] = {0};
    if (pcnt > 8) pcnt = 8;
    enum_phys(inst, &pcnt, phys);

    VkPhysicalDevice chosen = phys[0];
    MinVkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    for (uint32_t i = 0; i < pcnt; ++i) {
        get_props(phys[i], &props);
        if (strstr(props.deviceName, "llvmpipe") != NULL) {
            chosen = phys[i];
            break;
        }
    }
    get_props(chosen, &props);
    printf("[PASS] Vulkan device: %s (api=%u.%u.%u)\n",
           props.deviceName,
           (props.apiVersion >> 22) & 0x7Fu,
           (props.apiVersion >> 12) & 0x3FFu,
           props.apiVersion & 0xFFFu);

    uint32_t ecnt = 0;
    enum_dev_ext(chosen, NULL, &ecnt, NULL);
    MinVkExtensionProperties *exts = (MinVkExtensionProperties *)calloc(ecnt ? ecnt : 1u, sizeof(*exts));
    if (ecnt > 0) {
        enum_dev_ext(chosen, NULL, &ecnt, exts);
    }

    /* Filter device extensions through Y700 allowlist: only enable allowed ones */
    const char *req_exts[4];
    uint32_t req_cnt = 0;
    const char *candidates[] = { "VK_KHR_dynamic_rendering", "VK_KHR_synchronization2", "VK_KHR_maintenance5" };
    for (size_t c = 0; c < 3; ++c) {
        for (uint32_t i = 0; i < ecnt; ++i) {
            if (strcmp(exts[i].extensionName, candidates[c]) == 0 &&
                dw8_y700_sim_check_device_extension(candidates[c]) == 0) {
                req_exts[req_cnt++] = candidates[c];
                break;
            }
        }
    }
    free(exts);

    float prio = 1.0f;
    MinVkDeviceQueueCreateInfo qci = { 2, NULL, 0, 0, 1, &prio };
    MinVkDeviceCreateInfo dci = { 3, NULL, 0, 1, &qci, 0, NULL, req_cnt, req_exts, NULL };
    VkDevice dev = NULL;
    vr = create_dev(chosen, &dci, NULL, &dev);
    if (vr != 0 || !dev) {
        fprintf(stderr, "[FAIL] vkCreateDevice failed: %d\n", vr);
        if (dbg && destroy_dbg) destroy_dbg(inst, dbg, NULL);
        destroy_inst(inst, NULL);
        dlclose(vk);
        return 1;
    }
    printf("[PASS] Lavapipe VkDevice created with %u Y700-allowlisted extensions\n", req_cnt);

    destroy_dev(dev, NULL);
    if (dbg && destroy_dbg) destroy_dbg(inst, dbg, NULL);
    destroy_inst(inst, NULL);
    dlclose(vk);

    T_ASSERT(g_vuid_errors == 0u, "Vulkan Validation Layers VUID errors == 0");
    return 0;
}

int main(int argc, char **argv) {
    int run_vk = 1;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-vk-icd") == 0) run_vk = 0;
    }

    printf("=== Y700 4-Layer Digital Twin & Hooks Selftest ===\n");

    /* 1. Hooks & pattern scan + _orig fallback */
    T_ASSERT(dw8_mem_init() == 0, "Guest 4 GiB memory window initialized");
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
    dw8_x28_base = g_dw8_mem_base;
#endif
    T_ASSERT(dw8_mem_commit(0x00401000u, 0x1000u, DW8_PROT_RWX) == 0, "Committed .text page");
    const uint8_t sig[] = { 0x55u, 0x8Bu, 0xECu, 0x83u, 0xECu, 0x24u, 0x56u, 0x8Bu };
    memcpy(DW8_PTR(0x00401500u), sig, sizeof(sig));
    uint32_t found = dw8_pattern_scan(0x00401000u, 0x00402000u, sig, "xxx?xxxx");
    T_ASSERT(found == 0x00401500u, "dw8_pattern_scan matched wildcard signature");
    const uint8_t missing_sig[] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    T_ASSERT(dw8_pattern_scan(0x00401000u, 0x00402000u, missing_sig, "xxxx") == 0u,
             "dw8_pattern_scan returns 0 on miss");

    dw8_hooks_reset();
    dw8_lifted_fn orig_ptr = L_00401500_orig;
    T_ASSERT(dw8_register_hook("test_fn", 0x00401500u, hook_00401500, &orig_ptr) == 0,
             "dw8_register_hook registered hook_00401500");

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    unsetenv("DW8_FORCE_ORIG");
    unsetenv("DW8_DISABLE_HOOK_TEST_FN");
    dw8_lifted_fn fn = dw8_resolve_hook(0x00401500u, L_00401500_orig);
    fn(&cpu);
    T_ASSERT(g_hook_calls == 1 && g_orig_calls == 0, "Active hook invoked");

    setenv("DW8_DISABLE_HOOK_TEST_FN", "1", 1);
    fn = dw8_resolve_hook(0x00401500u, L_00401500_orig);
    fn(&cpu);
    T_ASSERT(g_hook_calls == 1 && g_orig_calls == 1, "DW8_DISABLE_HOOK_TEST_FN=1 routed to _orig");
    unsetenv("DW8_DISABLE_HOOK_TEST_FN");

    setenv("DW8_FORCE_ORIG", "1", 1);
    fn = dw8_resolve_hook(0x00401500u, L_00401500_orig);
    fn(&cpu);
    T_ASSERT(g_hook_calls == 1 && g_orig_calls == 2, "DW8_FORCE_ORIG=1 routed to _orig");
    unsetenv("DW8_FORCE_ORIG");

    /* 2. Y700 Sim Layer 2 checks */
    dw8_y700_sim_reset();
    const char *allow_path = getenv("DW8_Y700_SIM_ALLOWLIST");
    dw8_y700_sim_init(allow_path);
    T_ASSERT(dw8_y700_sim_get_allowlist_count() == 183u, "183 Vulkan extensions loaded");
    T_ASSERT(dw8_y700_sim_get_blocklist_count() == 9u, "9 NO-list Vulkan extensions loaded");

    const char *good_exts[] = {
        "VK_QCOM_tile_memory_heap",
        "VK_KHR_dynamic_rendering_local_read",
        "VK_KHR_maintenance5",
        "VK_GOOGLE_display_timing",
        "VK_EXT_swapchain_maintenance1"
    };
    T_ASSERT(dw8_y700_sim_check_device_extensions(5u, good_exts) == 0,
             "Allowlisted Y700 Vulkan extensions pass");

    /* Negative contract tests with strict abort temporarily disabled */
    dw8_y700_sim_set_strict_abort(0);
    T_ASSERT(dw8_y700_sim_check_device_extension("VK_EXT_shader_object") != 0,
             "NO-list VK_EXT_shader_object rejected");
    T_ASSERT(dw8_y700_sim_check_device_extension("VK_KHR_swapchain_maintenance1") != 0,
             "NO-list VK_KHR_swapchain_maintenance1 rejected");
    T_ASSERT(dw8_y700_sim_check_device_extension("VK_KHR_present_wait2") != 0,
             "NO-list VK_KHR_present_wait2 rejected");
    T_ASSERT(dw8_y700_sim_check_device_extension("VK_EXT_nonexistent_fake") != 0,
             "Unlisted extension rejected");

    uint32_t sim_bits = 0;
    T_ASSERT(dw8_y700_sim_check_image_create(
                 0u,
                 DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM,
                 37u, 3040u, 1904u, &sim_bits) == 0 && sim_bits == DW8_Y700_MEMTYPE_BITS_ATTACH_QCOM,
             "TILE_MEMORY_BIT_QCOM without MUTABLE_FORMAT simulates memoryTypeBits=0x0201");
    T_ASSERT(dw8_y700_sim_check_image_create(
                 DW8_Y700_VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                 DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM,
                 37u, 3040u, 1904u, &sim_bits) != 0,
             "MUTABLE_FORMAT_BIT + TILE_MEMORY_BIT_QCOM rejected");

    T_ASSERT(dw8_y700_sim_tile_heap_alloc(DW8_Y700_TILE_HEAP_BYTES, 10u) == 0,
             "Heap[2] 14.24 MiB exact cap accepted");
    T_ASSERT(dw8_y700_sim_tile_heap_alloc(1u, 10u) != 0,
             "Heap[2] overflow rejected");
    dw8_y700_sim_tile_heap_free(DW8_Y700_TILE_HEAP_BYTES);
    T_ASSERT(dw8_y700_sim_tile_heap_used() == 0ULL, "Heap[2] freed cleanly");

    T_ASSERT(dw8_y700_sim_check_qfot_barrier(1u, 0u, (1ULL << 11) /* TRANSFER */, (1ULL << 7)) == 0,
             "QF[1]->QF[0] TRANSFER stage QFOT passes");
    T_ASSERT(dw8_y700_sim_check_qfot_barrier(1u, 0u, (1ULL << 7) /* FRAGMENT */, (1ULL << 7)) != 0,
             "QF[1]->QF[0] Graphics stage QFOT rejected");

    /* Yellow-zone Adreno 840 limits, depthStencilSwizzleOneSupport=0, UBO align, alloc cap, RSS cap */
    volatile char ch_probe = (char)0xFF;
    T_ASSERT(((int)ch_probe) == 255, "ARM64 ABI parity: plain char is unsigned (-funsigned-char)");

    dw8_y700_sim_apply_thread_fp_env();
#if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__)
    T_ASSERT(dw8_y700_sim_is_ftz_enabled() == 1,
             "FP32 FTZ/DAZ enabled matching Adreno 840 shaderDenormFlushToZeroFloat32=1");
#endif

    T_ASSERT(dw8_y700_sim_check_depth_view_swizzle(DW8_Y700_VK_ASPECT_DEPTH_BIT, 3u, 3u, 3u, 3u) == 0,
             "Depth view swizzle (R,R,R,R) allowed");
    T_ASSERT(dw8_y700_sim_check_depth_view_swizzle(DW8_Y700_VK_ASPECT_DEPTH_BIT, 3u, 3u, 3u, DW8_Y700_VK_SWIZZLE_ONE) != 0,
             "Depth view swizzle containing SWIZZLE_ONE rejected (depthStencilSwizzleOneSupport==0)");
    T_ASSERT(dw8_y700_sim_check_depth_view_swizzle(DW8_Y700_VK_ASPECT_STENCIL_BIT, 0u, 0u, 0u, DW8_Y700_VK_SWIZZLE_ONE) != 0,
             "Stencil view swizzle containing SWIZZLE_ONE rejected");

    T_ASSERT(dw8_y700_sim_check_ubo_slice(256u, 4448u) == 0,
             "UBO slice 256B-aligned within 64 KiB allowed");
    T_ASSERT(dw8_y700_sim_check_ubo_slice(64u, 4448u) != 0,
             "UBO slice 64B-aligned rejected (minUniformBufferOffsetAlignment==256)");
    T_ASSERT(dw8_y700_sim_check_ubo_slice(128u, 4448u) != 0,
             "UBO slice 128B-aligned rejected (minUniformBufferOffsetAlignment==256)");
    T_ASSERT(dw8_y700_sim_check_ubo_slice(0u, 65537u) != 0,
             "UBO slice > 64 KiB rejected (maxUniformBufferRange==65536)");

    T_ASSERT(dw8_y700_sim_check_pipeline_limits(3u, 64u, 2u, 76u) == 0,
             "Pipeline limits within Adreno 840 caps pass");
    T_ASSERT(dw8_y700_sim_check_pipeline_limits(8u, 64u, 2u, 76u) != 0,
             "maxBoundDescriptorSets > 7 rejected");
    T_ASSERT(dw8_y700_sim_check_pipeline_limits(3u, 257u, 2u, 76u) != 0,
             "maxPushConstantsSize > 256 rejected");
    T_ASSERT(dw8_y700_sim_check_pipeline_limits(3u, 64u, 33u, 76u) != 0,
             "maxDescriptorSetUniformBuffersDynamic > 32 rejected");
    T_ASSERT(dw8_y700_sim_check_pipeline_limits(3u, 64u, 2u, 116u) != 0,
             "maxFragmentInputComponents > 112 rejected");

    T_ASSERT(dw8_y700_sim_check_alloc_size(DW8_Y700_MAX_SINGLE_ALLOC_BYTES) == 0,
             "vkAllocateMemory 1 GiB exact cap allowed");
    T_ASSERT(dw8_y700_sim_check_alloc_size(DW8_Y700_MAX_SINGLE_ALLOC_BYTES + 1ULL) != 0,
             "vkAllocateMemory > 1 GiB rejected");

    T_ASSERT(dw8_y700_sim_check_rss_budget(2048.0) == 0,
             "RSS 2048 MB within 4300 MB LMKD safety ceiling allowed");
    T_ASSERT(dw8_y700_sim_check_rss_budget(4301.0) != 0,
             "RSS > 4300 MB LMKD safety ceiling rejected");

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    (!defined(__has_feature) || (!__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)))
    T_ASSERT(dw8_y700_sim_get_worker_stack_size() == DW8_Y700_BIONIC_WORKER_STACK_BYTES,
             "Bionic worker thread stack cap == 1 MiB under DW8_Y700_SIM=1");
#endif

    /* Reset violation counter and re-enable strict abort for remaining positive checks */
    dw8_y700_sim_reset();
    dw8_y700_sim_set_strict_abort(1);

    /* PPM 3040x1904 dump check */
    const char *ppm_path = getenv("DW8_Y700_SIM_DUMP_FRAME");
    if (!ppm_path || !ppm_path[0]) ppm_path = "/tmp/y700_twin_test_3040x1904.ppm";
    uint8_t *fb = (uint8_t *)calloc((size_t)DW8_Y700_SIM_WIDTH * DW8_Y700_SIM_HEIGHT, 4u);
    T_ASSERT(fb != NULL, "Allocated 3040x1904 RGBA8 test buffer");
    for (uint32_t y = 0; y < 16u; ++y) {
        fb[(y * DW8_Y700_SIM_WIDTH + y) * 4u + 0u] = 255u;
        fb[(y * DW8_Y700_SIM_WIDTH + y) * 4u + 3u] = 255u;
    }
    T_ASSERT(dw8_y700_sim_dump_ppm(ppm_path, DW8_Y700_SIM_WIDTH, DW8_Y700_SIM_HEIGHT, fb, DW8_Y700_SIM_WIDTH * 4u) == 0,
             "Dumped 3040x1904 golden PPM frame");
    free(fb);
    struct stat st_ppm;
    T_ASSERT(stat(ppm_path, &st_ppm) == 0 && (size_t)st_ppm.st_size > (size_t)DW8_Y700_SIM_WIDTH * DW8_Y700_SIM_HEIGHT * 3u,
             "3040x1904 PPM size verified");

    if (run_vk) {
        if (run_lavapipe_validation_check() != 0) {
            return 1;
        }
    }

    /* 3. Layer 3 checks: Oryon 2+6 topology, sysfs, fault injection */
    dw8_y700_sim_topo_t topo;
    T_ASSERT(dw8_y700_sim_get_topology(&topo) == 0, "Oryon 2+6 topology retrieved");
    T_ASSERT(topo.online_cpus == 8u && topo.prime_mask == 0xC0u &&
             topo.perf_mask == 0x3Fu && topo.silver_mask == 0x00u,
             "Oryon 2+6 masks verified (prime=0xC0, perf=0x3F, silver=0x00)");

    char sbuf[256] = {0};
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/devices/system/cpu/cpu7/cpufreq/cpuinfo_max_freq", sbuf, sizeof(sbuf)) == 0 &&
             atoi(sbuf) == 4608000,
             "Sysfs mock cpu7 max_freq == 4608000 kHz");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/kgsl/kgsl-3d0/gpu_model", sbuf, sizeof(sbuf)) == 0 &&
             strncmp(sbuf, "Adreno840v2", 11) == 0,
             "Sysfs mock gpu_model == Adreno840v2");

    /* Extended sysfs parity: SELinux EACCES/ENOENT, cpuset, dual-L2 cluster, scaling freqs, bypass charging, trap zones */
    errno = 0;
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/power_supply/usb/current_now", sbuf, sizeof(sbuf)) == -1 && errno == EACCES,
             "SELinux EACCES mock on /sys/class/power_supply/usb/current_now");
    errno = 0;
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/kgsl/kgsl-3d0", sbuf, sizeof(sbuf)) == -1 && errno == EACCES,
             "SELinux EACCES mock on /sys/class/kgsl/kgsl-3d0 directory");
    errno = 0;
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/kgsl/kgsl-3d0/devfreq", sbuf, sizeof(sbuf)) == -1 && errno == ENOENT,
             "ENOENT mock on /sys/class/kgsl/kgsl-3d0/devfreq");
    T_ASSERT(dw8_y700_sim_read_sysfs("/dev/cpuset/audio-app/cpus", sbuf, sizeof(sbuf)) == 0 && strncmp(sbuf, "0-1", 3) == 0,
             "Sysfs mock /dev/cpuset/audio-app/cpus == 0-1");
    T_ASSERT(dw8_y700_sim_read_sysfs("/dev/cpuset/background/cpus", sbuf, sizeof(sbuf)) == 0 && strncmp(sbuf, "0-5", 3) == 0,
             "Sysfs mock /dev/cpuset/background/cpus == 0-5");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/devices/system/cpu/cpu0/cache/index2/shared_cpu_list", sbuf, sizeof(sbuf)) == 0 &&
             strncmp(sbuf, "0-5", 3) == 0,
             "Dual-L2 cluster 0 shared_cpu_list == 0-5");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/devices/system/cpu/cpu7/cache/index2/shared_cpu_list", sbuf, sizeof(sbuf)) == 0 &&
             strncmp(sbuf, "6-7", 3) == 0,
             "Dual-L2 cluster 1 shared_cpu_list == 6-7");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/devices/system/cpu/cpu7/cpufreq/scaling_available_frequencies", sbuf, sizeof(sbuf)) == 0 &&
             strstr(sbuf, "4396800") != NULL,
             "Prime scaling_available_frequencies includes 4396800 kHz");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/thermal/thermal_zone59/temp", sbuf, sizeof(sbuf)) == 0 && atoi(sbuf) == 40,
             "Non-temperature trap tz59 (socd) == 40");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/thermal/thermal_zone74/temp", sbuf, sizeof(sbuf)) == 0 && atoi(sbuf) == 3994,
             "Non-temperature trap tz74 (vbat mV) == 3994");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/thermal/thermal_zone98/temp", sbuf, sizeof(sbuf)) == 0 && atoi(sbuf) == 64767,
             "Outlier trap tz98 (pmih010x_lite_tz) == 64767");

    dw8_y700_sim_set_bypass_charging(1);
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/power_supply/battery/status", sbuf, sizeof(sbuf)) == 0 &&
             strncmp(sbuf, "Not charging", 12) == 0,
             "Bypass charging status == Not charging");
    T_ASSERT(dw8_y700_sim_read_sysfs("/sys/class/power_supply/battery/power_now", sbuf, sizeof(sbuf)) == 0 &&
             atoi(sbuf) == 0,
             "Bypass charging power_now == 0");

#ifdef DW8_HAVE_Y700_TELEMETRY
    dw8_telemetry_snapshot_t snap;
    T_ASSERT(dw8_telemetry_poll_once(&snap) == 0 &&
             snap.bypass_charging == 1 &&
             snap.battery_temp_c > 20.0f && snap.battery_temp_c < 35.0f &&
             snap.skin_max_c > 25.0f && snap.skin_max_c < 35.0f &&
             snap.cpu_prime_max_c > 25.0f && snap.cpu_prime_max_c < 40.0f &&
             snap.gpu_max_c > 25.0f && snap.gpu_max_c < 40.0f &&
             snap.power_w == 0.0f,
             "dw8_telemetry_poll_once immune to tz59/tz74/tz98 traps and handles bypass charging");
#endif
    dw8_y700_sim_set_bypass_charging(0);

    setenv("DW8_Y700_SIM_FAULT_INJECT", "io_uring,addr_2gb", 0);
    errno = 0;
    T_ASSERT(dw8_y700_sim_fault_io_uring() == -1 && errno == EACCES,
             "io_uring fault injection returns -1 / EACCES");
    errno = 0;
    T_ASSERT(dw8_y700_sim_check_guest_addr(0x80000000ULL, 4096ULL) == -1 && errno == ENOMEM,
             ">=0x80000000 address rejected cleanly (ENOMEM)");
    T_ASSERT(dw8_y700_sim_check_guest_addr(0x7FFF0000ULL, 4096ULL) == 0,
             "<0x80000000 address accepted");

    /* 4. Layer 4 checks: SDK 36 lifecycle / hot-recovery < 20 ms */
    mock_lc_state_t lc = {0, 0, 0};
    double max_rec_ms = 999.0;
    T_ASSERT(dw8_y700_sim_run_lifecycle_stress(mock_lifecycle_cb, &lc, 10u, &max_rec_ms) == 0 &&
             lc.recoveries == 10u && max_rec_ms < 20.0,
             "Layer 4 lifecycle stress (10 cycles, <20 ms hot-recovery) passed");
    printf("  Max lifecycle hot-recovery latency: %.3f ms\n", max_rec_ms);

    T_ASSERT(dw8_y700_sim_get_violation_count() == 0u, "Zero DW8_Y700_SIM contract violations");
    dw8_mem_shutdown();
    printf("=== Y700 TWIN SELFTEST PASSED ===\n");
    return 0;
}
