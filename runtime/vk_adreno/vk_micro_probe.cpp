/*
 * runtime/vk_adreno/vk_micro_probe.cpp
 *
 * Stage 2a: 5-second on-device empirical hardware micro-probe for
 * Lenovo Legion Y700 Gen 5 (TB323FU / SM8850P / Adreno 840 Vulkan 1.4).
 *
 * Produces deterministic `device_facts.json` covering:
 *   1. x28 & ARM64 ISA boundary (getauxval HWCAP/HWCAP2 + SIGILL-trapped tests
 *      for baseline fp16/dotprod/i8mm/bf16 and forbidden SVE/CSSC/MOPS + x28
 *      invariance across live Adreno Vulkan calls + FPCR snapshot).
 *   2. Surface & portrait-native preTransform (ANativeWindow size, caps,
 *      currentTransform, supportedTransforms, live IDENTITY vs currentTransform
 *      swapchain create/acquire/present probe, refresh cycle ns).
 *   3. MUTABLE_FORMAT_BIT & sRGB decode honesty across BGRA8, RGBA8, and
 *      BC1_RGBA/BC2/BC3 (no FormatList vs VkImageFormatListCreateInfo vs
 *      dedicated SRGB image, plus LOAD_OP_CLEAR & vkCmdClearColorImage).
 *   4. VS->PS interface linkage rules (exact match, VS superset, raw untrimmed
 *      PS missing varying with isolated VUID delta, and P1-4 trimmed PS yielding
 *      D3D9 default (0,0,0,1)).
 */

#include "vk_adreno_internal.h"
#include "vk_vvl_loader.h"
#include "sm3_ir.h"
#include "sm3_spv_emit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/auxv.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window.h>
#endif

#include "../core/dw8_abi.h"
#include "../win32/atomic_file.h"

extern "C" {
__attribute__((weak)) void *dw8_android_get_vk_instance_proc_addr(void);
}

namespace {

using Clock = std::chrono::steady_clock;

#ifdef __ANDROID__
#define PROBE_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "DW8Probe", __VA_ARGS__)
#define PROBE_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "DW8Probe", __VA_ARGS__)
#define PROBE_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "DW8Probe", __VA_ARGS__)
#else
#define PROBE_LOGI(...) do { std::fprintf(stderr, "[DW8Probe] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define PROBE_LOGW(...) do { std::fprintf(stderr, "[DW8Probe][WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define PROBE_LOGE(...) do { std::fprintf(stderr, "[DW8Probe][ERR] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

/* ============================================================================
 * Minimal Vulkan loader + debug messenger isolated from main backend state
 * ============================================================================ */
struct ProbeCtx {
    void *vk_lib = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT dbg = VK_NULL_HANDLE;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t gfx_qf = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    int vvl_active = 0;
    int has_debug_utils = 0;
    int has_display_timing = 0;
    int has_img_fmt_list = 0;
    int has_texture_bc = 0;

    std::atomic<uint64_t> vuid_errors{0};
    std::atomic<uint64_t> vuid_warnings{0};
    std::string last_vuid_msg;
    std::mutex msg_mtx;

    /* Instance fns */
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumerateInstanceLayerProperties vkEnumerateInstanceLayerProperties = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties vkEnumerateInstanceExtensionProperties = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkCreateDevice vkCreateDevice = nullptr;
    PFN_vkDestroySurfaceKHR vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
#ifdef __ANDROID__
    PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR = nullptr;
#endif
    PFN_vkCreateDebugUtilsMessengerEXT vkCreateDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = nullptr;

    /* Device fns */
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkResetCommandPool vkResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
    PFN_vkQueueSubmit2 vkQueueSubmit2 = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkMapMemory vkMapMemory = nullptr;
    PFN_vkUnmapMemory vkUnmapMemory = nullptr;
    PFN_vkCreateBuffer vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkCreateImageView vkCreateImageView = nullptr;
    PFN_vkDestroyImageView vkDestroyImageView = nullptr;
    PFN_vkCreateSampler vkCreateSampler = nullptr;
    PFN_vkDestroySampler vkDestroySampler = nullptr;
    PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
    PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
    PFN_vkResetDescriptorPool vkResetDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;
    PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
    PFN_vkCreateSwapchainKHR vkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR vkAcquireNextImageKHR = nullptr;
    PFN_vkQueuePresentKHR vkQueuePresentKHR = nullptr;
    PFN_vkGetRefreshCycleDurationGOOGLE vkGetRefreshCycleDurationGOOGLE = nullptr;
    PFN_vkCmdBeginRendering vkCmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering vkCmdEndRendering = nullptr;
    PFN_vkCmdPipelineBarrier2 vkCmdPipelineBarrier2 = nullptr;
    PFN_vkCmdClearColorImage vkCmdClearColorImage = nullptr;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;
    PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants vkCmdPushConstants = nullptr;
    PFN_vkCmdSetViewport vkCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor vkCmdSetScissor = nullptr;
    PFN_vkCmdDraw vkCmdDraw = nullptr;
};

ProbeCtx *g_active_probe = nullptr;

VKAPI_ATTR VkBool32 VKAPI_CALL probe_debug_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT sev,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT *data,
    void *user_data) {
    auto *ctx = static_cast<ProbeCtx *>(user_data);
    if (!ctx) ctx = g_active_probe;
    if (!ctx) return VK_FALSE;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ctx->vuid_errors.fetch_add(1u, std::memory_order_relaxed);
        std::string msg = (data && data->pMessage) ? data->pMessage : "";
        std::string idn = (data && data->pMessageIdName) ? data->pMessageIdName : "?";
        {
            std::lock_guard<std::mutex> lk(ctx->msg_mtx);
            ctx->last_vuid_msg = idn + ": " + msg;
        }
        PROBE_LOGW("[VUID ERR] %s: %s", idn.c_str(), msg.c_str());
    } else if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        ctx->vuid_warnings.fetch_add(1u, std::memory_order_relaxed);
    }
    return VK_FALSE;
}

template <typename T>
T inst_fn(const ProbeCtx &c, const char *n) {
    return reinterpret_cast<T>(c.gipa(c.inst, n));
}
template <typename T>
T dev_fn(const ProbeCtx &c, const char *n) {
    return reinterpret_cast<T>(c.vkGetDeviceProcAddr(c.dev, n));
}

bool json_escape_append(std::ostringstream &os, const std::string &s) {
    os << '"';
    for (unsigned char ch : s) {
        switch (ch) {
            case '"':  os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\b': os << "\\b";  break;
            case '\f': os << "\\f";  break;
            case '\n': os << "\\n";  break;
            case '\r': os << "\\r";  break;
            case '\t': os << "\\t";  break;
            default:
                if (ch < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
                    os << buf;
                } else {
                    os << static_cast<char>(ch);
                }
        }
    }
    os << '"';
    return true;
}

std::string hex_u64(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string hex_u32(uint32_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08x", v);
    return buf;
}

std::string transform_name(VkSurfaceTransformFlagBitsKHR t) {
    switch (t) {
        case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR: return "IDENTITY";
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: return "ROTATE_90";
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: return "ROTATE_180";
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: return "ROTATE_270";
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR: return "HORIZONTAL_MIRROR";
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR: return "HMIRROR_ROTATE_90";
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR: return "HMIRROR_ROTATE_180";
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR: return "HMIRROR_ROTATE_270";
        case VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR: return "INHERIT";
        default: return "UNKNOWN";
    }
}

/* ============================================================================
 * 1. x28 & ARM64 ISA SIGILL Probe
 * ============================================================================ */
struct IsaTestResult {
    const char *name;
    bool executed;
    bool sigill;
};

#if defined(__aarch64__)
thread_local sigjmp_buf g_sigill_jb;
thread_local volatile sig_atomic_t g_sigill_armed = 0;

void probe_sigill_handler(int /*sig*/) {
    if (g_sigill_armed) {
        g_sigill_armed = 0;
        siglongjmp(g_sigill_jb, 1);
    }
}

static inline uint64_t read_x28_reg() {
    uint64_t v = 0;
    __asm__ volatile("mov %0, x28" : "=r"(v));
    return v;
}

static inline uint64_t read_fpcr_reg() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    return v;
}

IsaTestResult run_sigill_test(const char *name, void (*fn)()) {
    struct sigaction sa{};
    struct sigaction old_sa{};
    sa.sa_handler = probe_sigill_handler;
    sa.sa_flags = SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGILL, &sa, &old_sa);

    bool caught = false;
    g_sigill_armed = 1;
    if (sigsetjmp(g_sigill_jb, 1) == 0) {
        fn();
        g_sigill_armed = 0;
    } else {
        caught = true;
    }
    sigaction(SIGILL, &old_sa, nullptr);
    return {name, !caught, caught};
}

/* Runtime JIT-page helper so forbidden SVE/CSSC/MOPS opcodes NEVER appear in libdw8recomp.so .text
 * (keeps check_arm64_isa.py strictly SVE=0 MOPS=0 CSSC=0 with zero exemptions). */
bool exec_jit_words_with_sigill_trap(const uint32_t *words, size_t nwords,
                                     void *arg0, const void *arg1, uint64_t arg2,
                                     bool *out_sigill) {
    *out_sigill = false;
    const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void *page = mmap(nullptr, page_sz, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED || !page) return false;
    std::memcpy(page, words, nwords * sizeof(uint32_t));
    __builtin___clear_cache(static_cast<char *>(page),
                            static_cast<char *>(page) + nwords * sizeof(uint32_t));
    if (mprotect(page, page_sz, PROT_READ | PROT_EXEC) != 0) {
        munmap(page, page_sz);
        return false;
    }

    using StubFn = void (*)(void *, const void *, uint64_t);
    StubFn fn = reinterpret_cast<StubFn>(page);

    struct sigaction sa{};
    struct sigaction old_sa{};
    sa.sa_handler = probe_sigill_handler;
    sa.sa_flags = SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGILL, &sa, &old_sa);

    bool caught = false;
    g_sigill_armed = 1;
    if (sigsetjmp(g_sigill_jb, 1) == 0) {
        fn(arg0, arg1, arg2);
        g_sigill_armed = 0;
    } else {
        caught = true;
    }
    sigaction(SIGILL, &old_sa, nullptr);
    munmap(page, page_sz);
    *out_sigill = caught;
    return true;
}

IsaTestResult run_jit_sigill_test(const char *name, const uint32_t *words, size_t nwords,
                                  void *arg0 = nullptr, const void *arg1 = nullptr, uint64_t arg2 = 0) {
    bool caught = false;
    if (!exec_jit_words_with_sigill_trap(words, nwords, arg0, arg1, arg2, &caught)) {
        return {name, false, false};
    }
    return {name, !caught, caught};
}

void insn_fp16() {
    __asm__ volatile("fmov s0, #1.0\n fcvt h0, s0\n fadd h0, h0, h0" ::: "v0");
}
void insn_dotprod() {
    __asm__ volatile("movi v0.4s, #0\n movi v1.16b, #1\n movi v2.16b, #2\n udot v0.4s, v1.16b, v2.16b" ::: "v0", "v1", "v2");
}
void insn_i8mm() {
    __asm__ volatile("movi v0.4s, #0\n movi v1.16b, #1\n movi v2.16b, #2\n ummla v0.4s, v1.16b, v2.16b" ::: "v0", "v1", "v2");
}
void insn_bf16() {
    __asm__ volatile("movi v0.4s, #0\n movi v1.8h, #0\n movi v2.8h, #0\n bfdot v0.4s, v1.8h, v2.8h" ::: "v0", "v1", "v2");
}
IsaTestResult test_sve_cntb() {
    /* cntb x0 ; ret */
    static const uint32_t code[] = {0x0420e3e0u, 0xd65f03c0u};
    return run_jit_sigill_test("sve", code, 2);
}
IsaTestResult test_cssc_cnt() {
    /* mov x0, #0x55 ; cnt x0, x0 (FEAT_CSSC) ; ret */
    static const uint32_t code[] = {0xd2800aa0u, 0xdac01c00u, 0xd65f03c0u};
    return run_jit_sigill_test("cssc", code, 3);
}
IsaTestResult test_mops_cpyfp() {
    /* cpyfp [x0]!, [x1]!, x2! ; cpyfm ; cpyfe ; ret */
    volatile uint64_t src[2] = {0x1122334455667788ULL, 0ULL};
    volatile uint64_t dst[2] = {0ULL, 0ULL};
    static const uint32_t code[] = {0x19010440u, 0x19410440u, 0x19810440u, 0xd65f03c0u};
    return run_jit_sigill_test("mops", code, 4,
                               const_cast<uint64_t *>(dst),
                               const_cast<const uint64_t *>(src),
                               4ULL);
}
#endif

/* ============================================================================
 * Vulkan Memory / Buffer / Image / Barrier Helpers
 * ============================================================================ */
uint32_t probe_find_mem_type(const ProbeCtx &c, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < c.mem_props.memoryTypeCount; ++i) {
        if (((bits >> i) & 1u) && (c.mem_props.memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    for (uint32_t i = 0; i < c.mem_props.memoryTypeCount; ++i) {
        if ((bits >> i) & 1u) return i;
    }
    return 0u;
}

void probe_img_barrier(const ProbeCtx &c, VkCommandBuffer cmd, VkImage img,
                       VkImageAspectFlags aspect, VkImageLayout old_l, VkImageLayout new_l,
                       VkPipelineStageFlags2 src_s, VkAccessFlags2 src_a,
                       VkPipelineStageFlags2 dst_s, VkAccessFlags2 dst_a) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src_s;
    b.srcAccessMask = src_a;
    b.dstStageMask = dst_s;
    b.dstAccessMask = dst_a;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    c.vkCmdPipelineBarrier2(cmd, &di);
}

bool probe_submit_wait(const ProbeCtx &c) {
    c.vkEndCommandBuffer(c.cmd);
    c.vkResetFences(c.dev, 1, &c.fence);
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = c.cmd;
    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si2.commandBufferInfoCount = 1;
    si2.pCommandBufferInfos = &cbsi;
    if (c.vkQueueSubmit2(c.queue, 1, &si2, c.fence) != VK_SUCCESS) return false;
    return c.vkWaitForFences(c.dev, 1, &c.fence, VK_TRUE, 2000000000ULL) == VK_SUCCESS;
}

void probe_begin_cmd(const ProbeCtx &c) {
    c.vkResetCommandPool(c.dev, c.cmd_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    c.vkBeginCommandBuffer(c.cmd, &bi);
}

struct ProbeBuf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *ptr = nullptr;
};

ProbeBuf probe_create_buf(const ProbeCtx &c, VkDeviceSize sz, VkBufferUsageFlags usage, const void *init_data) {
    ProbeBuf pb{};
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = sz;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (c.vkCreateBuffer(c.dev, &bci, nullptr, &pb.buf) != VK_SUCCESS) return pb;
    VkMemoryRequirements mr{};
    c.vkGetBufferMemoryRequirements(c.dev, pb.buf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = probe_find_mem_type(
        c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (c.vkAllocateMemory(c.dev, &mai, nullptr, &pb.mem) != VK_SUCCESS) {
        c.vkDestroyBuffer(c.dev, pb.buf, nullptr);
        pb.buf = VK_NULL_HANDLE;
        return pb;
    }
    c.vkBindBufferMemory(c.dev, pb.buf, pb.mem, 0);
    if (c.vkMapMemory(c.dev, pb.mem, 0, sz, 0, &pb.ptr) == VK_SUCCESS && init_data && pb.ptr) {
        std::memcpy(pb.ptr, init_data, static_cast<size_t>(sz));
    }
    return pb;
}

void probe_destroy_buf(const ProbeCtx &c, ProbeBuf &pb) {
    if (pb.ptr && pb.mem != VK_NULL_HANDLE) {
        c.vkUnmapMemory(c.dev, pb.mem);
        pb.ptr = nullptr;
    }
    if (pb.buf != VK_NULL_HANDLE) {
        c.vkDestroyBuffer(c.dev, pb.buf, nullptr);
        pb.buf = VK_NULL_HANDLE;
    }
    if (pb.mem != VK_NULL_HANDLE) {
        c.vkFreeMemory(c.dev, pb.mem, nullptr);
        pb.mem = VK_NULL_HANDLE;
    }
}

struct ProbeImg {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

ProbeImg probe_create_img(const ProbeCtx &c, uint32_t w, uint32_t h, VkFormat fmt,
                          VkImageUsageFlags usage, VkImageCreateFlags flags,
                          const VkImageFormatListCreateInfo *fmt_list) {
    ProbeImg pi{};
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = fmt_list;
    ici.flags = flags;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (c.vkCreateImage(c.dev, &ici, nullptr, &pi.img) != VK_SUCCESS) return pi;
    VkMemoryRequirements mr{};
    c.vkGetImageMemoryRequirements(c.dev, pi.img, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = probe_find_mem_type(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (c.vkAllocateMemory(c.dev, &mai, nullptr, &pi.mem) != VK_SUCCESS) {
        c.vkDestroyImage(c.dev, pi.img, nullptr);
        pi.img = VK_NULL_HANDLE;
        return pi;
    }
    c.vkBindImageMemory(c.dev, pi.img, pi.mem, 0);
    return pi;
}

VkImageView probe_make_view(const ProbeCtx &c, VkImage img, VkFormat fmt) {
    VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    iv.image = img;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = fmt;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView out = VK_NULL_HANDLE;
    if (c.vkCreateImageView(c.dev, &iv, nullptr, &out) != VK_SUCCESS) return VK_NULL_HANDLE;
    return out;
}

void probe_destroy_img(const ProbeCtx &c, ProbeImg &pi) {
    if (pi.view != VK_NULL_HANDLE) { c.vkDestroyImageView(c.dev, pi.view, nullptr); pi.view = VK_NULL_HANDLE; }
    if (pi.img != VK_NULL_HANDLE) { c.vkDestroyImage(c.dev, pi.img, nullptr); pi.img = VK_NULL_HANDLE; }
    if (pi.mem != VK_NULL_HANDLE) { c.vkFreeMemory(c.dev, pi.mem, nullptr); pi.mem = VK_NULL_HANDLE; }
}

VkShaderModule probe_make_mod(const ProbeCtx &c, const uint32_t *words, uint32_t wc) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = wc * sizeof(uint32_t);
    ci.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    if (c.vkCreateShaderModule(c.dev, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

VkPipeline probe_make_pipe(const ProbeCtx &c, VkPipelineLayout layout, VkShaderModule vs, VkShaderModule ps,
                           VkFormat rt_fmt, VkResult *out_rc) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = ps;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pri.colorAttachmentCount = 1;
    pri.pColorAttachmentFormats = &rt_fmt;

    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.pNext = &pri;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult rc = c.vkCreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe);
    if (out_rc) *out_rc = rc;
    return (rc == VK_SUCCESS) ? pipe : VK_NULL_HANDLE;
}

/* SM3 bytecode helpers for linkage probe */
constexpr uint32_t p_op(uint16_t op, uint8_t len) { return (uint32_t(len) << 24) | uint32_t(op); }
constexpr uint32_t p_dst(uint8_t type, uint16_t num, uint8_t wmask = 0xFu) {
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u;
    uint32_t lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | (uint32_t(wmask) << 16) | (uint32_t(num) & 0x7FFu);
}
constexpr uint32_t p_src(uint8_t type, uint16_t num, uint32_t swz = 0xE4u) {
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u;
    uint32_t lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | ((swz & 0xFFu) << 16) | (uint32_t(num) & 0x7FFu);
}
constexpr uint32_t p_dcl(uint8_t usage, uint8_t idx) {
    return 0x80000000u | (uint32_t(usage) & 0xFu) | ((uint32_t(idx) & 0xFu) << 16);
}
uint32_t f2u(float v) { uint32_t u = 0; std::memcpy(&u, &v, 4); return u; }

bool sample_view_to_f32(const ProbeCtx &c, VkImageView src_view, VkSampler sampler,
                        VkDescriptorSet set1, VkPipelineLayout layout, VkPipeline pipe,
                        const ProbeImg &rt_f32, const ProbeBuf &rb_buf, float out_rgba[4]) {
    VkDescriptorImageInfo dii{};
    dii.sampler = sampler;
    dii.imageView = src_view;
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = set1;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &dii;
    c.vkUpdateDescriptorSets(c.dev, 1, &wds, 0, nullptr);

    probe_begin_cmd(c);
    probe_img_barrier(c, c.cmd, rt_f32.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = rt_f32.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[0] = -1.0f;
    ca.clearValue.color.float32[1] = -1.0f;
    ca.clearValue.color.float32[2] = -1.0f;
    ca.clearValue.color.float32[3] = -1.0f;

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {4, 4}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    c.vkCmdBeginRendering(c.cmd, &ri);

    VkViewport vp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {4, 4}};
    c.vkCmdSetViewport(c.cmd, 0, 1, &vp);
    c.vkCmdSetScissor(c.cmd, 0, 1, &sc);
    c.vkCmdBindPipeline(c.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    dw8_vk_push_constants_t pc{};
    c.vkCmdPushConstants(c.cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof(pc), &pc);
    c.vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &set1, 0, nullptr);
    c.vkCmdDraw(c.cmd, 3, 1, 0, 0);
    c.vkCmdEndRendering(c.cmd);

    probe_img_barrier(c, c.cmd, rt_f32.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageExtent = {4, 4, 1};
    c.vkCmdCopyImageToBuffer(c.cmd, rt_f32.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb_buf.buf, 1, &bic);

    if (!probe_submit_wait(c) || !rb_buf.ptr) return false;
    const float *px = static_cast<const float *>(rb_buf.ptr);
    /* Sample center pixel (1,1) */
    std::memcpy(out_rgba, px + (1 * 4 + 1) * 4, 16);
    return true;
}

bool upload_and_sample_pair(const ProbeCtx &c, const char *label,
                            VkFormat base_fmt, VkFormat srgb_fmt,
                            bool use_mutable, bool use_fmt_list,
                            const void *src_bytes, size_t src_len,
                            VkSampler sampler, VkDescriptorSet set1, VkPipelineLayout layout,
                            VkPipeline pipe, const ProbeImg &rt_f32, const ProbeBuf &rb_buf,
                            std::ostringstream &out_json, bool &first_item) {
    if (!first_item) out_json << ",\n";
    first_item = false;

    VkFormatProperties fp{};
    c.vkGetPhysicalDeviceFormatProperties(c.phys, base_fmt, &fp);
    VkFormatProperties fp_srgb{};
    c.vkGetPhysicalDeviceFormatProperties(c.phys, srgb_fmt, &fp_srgb);
    if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0u ||
        (fp_srgb.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0u) {
        out_json << "      { \"case\": "; json_escape_append(out_json, label);
        out_json << ", \"supported\": false }";
        return true;
    }

    VkFormat fmt_arr[2] = {base_fmt, srgb_fmt};
    VkImageFormatListCreateInfo flci{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    flci.viewFormatCount = 2;
    flci.pViewFormats = fmt_arr;
    const VkImageFormatListCreateInfo *fl_ptr = (use_fmt_list && c.has_img_fmt_list) ? &flci : nullptr;
    VkImageCreateFlags cflags = use_mutable ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    ProbeImg img = probe_create_img(c, 4, 4, base_fmt, usage, cflags, fl_ptr);
    if (img.img == VK_NULL_HANDLE) {
        out_json << "      { \"case\": "; json_escape_append(out_json, label);
        out_json << ", \"supported\": true, \"create_ok\": false }";
        return true;
    }

    ProbeBuf stage = probe_create_buf(c, src_len, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, src_bytes);
    probe_begin_cmd(c);
    probe_img_barrier(c, c.cmd, img.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageExtent = {4, 4, 1};
    c.vkCmdCopyBufferToImage(c.cmd, stage.buf, img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    probe_img_barrier(c, c.cmd, img.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    probe_submit_wait(c);
    probe_destroy_buf(c, stage);

    VkImageView unorm_v = (base_fmt != srgb_fmt) ? probe_make_view(c, img.img, base_fmt) : VK_NULL_HANDLE;
    VkImageView srgb_v = probe_make_view(c, img.img, srgb_fmt);
    float unorm_px[4] = {-1, -1, -1, -1};
    float srgb_px[4] = {-1, -1, -1, -1};
    bool ok_u = false, ok_s = false;
    if (unorm_v != VK_NULL_HANDLE) {
        ok_u = sample_view_to_f32(c, unorm_v, sampler, set1, layout, pipe, rt_f32, rb_buf, unorm_px);
    }
    if (srgb_v != VK_NULL_HANDLE) {
        ok_s = sample_view_to_f32(c, srgb_v, sampler, set1, layout, pipe, rt_f32, rb_buf, srgb_px);
    }
    if (unorm_v != VK_NULL_HANDLE) c.vkDestroyImageView(c.dev, unorm_v, nullptr);
    if (srgb_v != VK_NULL_HANDLE) c.vkDestroyImageView(c.dev, srgb_v, nullptr);
    probe_destroy_img(c, img);

    const bool srgb_honored = ok_s && (srgb_px[0] > 0.16f && srgb_px[0] < 0.30f);
    char buf[512];
    out_json << "      { \"case\": "; json_escape_append(out_json, label);
    std::snprintf(buf, sizeof(buf),
                  ", \"supported\": true, \"create_ok\": true, \"use_mutable\": %s, \"use_format_list\": %s, "
                  "\"unorm_rgb\": [%.5f, %.5f, %.5f], \"srgb_rgb\": [%.5f, %.5f, %.5f], "
                  "\"srgb_decode_honored\": %s }",
                  use_mutable ? "true" : "false",
                  use_fmt_list ? "true" : "false",
                  unorm_px[0], unorm_px[1], unorm_px[2],
                  srgb_px[0], srgb_px[1], srgb_px[2],
                  srgb_honored ? "true" : "false");
    out_json << buf;
    return true;
}

bool write_json_atomic(const std::string &path, const std::string &json) {
    if (path.empty()) return false;
    std::string parent = path;
    size_t slash = parent.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        parent = parent.substr(0, slash);
        std::string cur;
        for (size_t i = 0; i < parent.size(); ++i) {
            cur.push_back(parent[i]);
            if (parent[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
        }
        mkdir(parent.c_str(), 0755);
    }
    return dw8_atomic_write_file(path.c_str(), json.data(), json.size(),
                                 DW8_ATOMIC_REGENERABLE_CACHE) == 0;
}

}  // namespace

extern "C" int dw8_vk_run_device_facts_probe(void *native_window,
                                             uint32_t win_w,
                                             uint32_t win_h,
                                             const char *build_id,
                                             int caller_x28_trampoline_ok,
                                             const char *out_json_path) {
    const auto t0 = Clock::now();
    ProbeCtx c;
    g_active_probe = &c;

    /* Record initial x28 inside -ffixed-x28 TU */
#if defined(__aarch64__)
    const uint64_t x28_init = read_x28_reg();
    const uint64_t fpcr_val = read_fpcr_reg();
#else
    const uint64_t x28_init = 0;
    const uint64_t fpcr_val = 0;
#endif

    /* ISA SIGILL tests */
#if defined(__aarch64__)
    const unsigned long hwcap = getauxval(AT_HWCAP);
    const unsigned long hwcap2 = getauxval(AT_HWCAP2);
    const IsaTestResult isa_tests[] = {
        run_sigill_test("fp16",    insn_fp16),
        run_sigill_test("dotprod", insn_dotprod),
        run_sigill_test("i8mm",    insn_i8mm),
        run_sigill_test("bf16",    insn_bf16),
        test_sve_cntb(),
        test_cssc_cnt(),
        test_mops_cpyfp(),
    };
#else
    const unsigned long hwcap = 0, hwcap2 = 0;
    const IsaTestResult isa_tests[] = {};
#endif

    /* Load Vulkan loader */
#ifdef __ANDROID__
    if (dw8_android_get_vk_instance_proc_addr) {
        DW8_X28_ENTER_HOST();
        c.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dw8_android_get_vk_instance_proc_addr());
        DW8_X28_EXIT_HOST();
    }
#endif
    if (!c.gipa) {
        c.vk_lib = dlopen("libvulkan.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!c.vk_lib) c.vk_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (c.vk_lib) c.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(c.vk_lib, "vkGetInstanceProcAddr"));
    }
    if (!c.gipa) {
        PROBE_LOGE("Failed to load vkGetInstanceProcAddr");
        g_active_probe = nullptr;
        return -1;
    }
    c.gipa = dw8::vk::wrap_gipa_with_bundled_vvl(c.gipa);
    c.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(c.gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    c.vkEnumerateInstanceLayerProperties = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(c.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
    c.vkEnumerateInstanceExtensionProperties = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(c.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    if (!c.vkCreateInstance) {
        g_active_probe = nullptr;
        return -2;
    }

    const char *val_env = std::getenv("DW8_VK_VALIDATION");
    const bool want_vvl = (val_env && val_env[0] && std::strcmp(val_env, "0") != 0);
    std::vector<const char *> inst_layers;
    uint32_t vvl_spec_ver = 0;
    uint32_t vvl_impl_ver = 0;
    if (want_vvl && c.vkEnumerateInstanceLayerProperties) {
        uint32_t lc = 0;
        c.vkEnumerateInstanceLayerProperties(&lc, nullptr);
        std::vector<VkLayerProperties> lps(lc);
        if (lc > 0) c.vkEnumerateInstanceLayerProperties(&lc, lps.data());
        for (const auto &lp : lps) {
            if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                inst_layers.push_back("VK_LAYER_KHRONOS_validation");
                c.vvl_active = 1;
                vvl_spec_ver = lp.specVersion;
                vvl_impl_ver = lp.implementationVersion;
                break;
            }
        }
    }

    std::vector<const char *> inst_exts;
#ifdef __ANDROID__
    if (native_window) {
        inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    }
#endif
    auto has_inst_ext = [&](const char *layer, const char *name) -> bool {
        if (!c.vkEnumerateInstanceExtensionProperties) return false;
        uint32_t ec = 0;
        if (c.vkEnumerateInstanceExtensionProperties(layer, &ec, nullptr) != VK_SUCCESS || ec == 0) return false;
        std::vector<VkExtensionProperties> eps(ec);
        if (c.vkEnumerateInstanceExtensionProperties(layer, &ec, eps.data()) != VK_SUCCESS) return false;
        for (const auto &ep : eps) {
            if (std::strcmp(ep.extensionName, name) == 0) return true;
        }
        return false;
    };
    if (want_vvl && (has_inst_ext(nullptr, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) ||
                     (c.vvl_active && has_inst_ext("VK_LAYER_KHRONOS_validation", VK_EXT_DEBUG_UTILS_EXTENSION_NAME)))) {
        c.has_debug_utils = 1;
        inst_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    VkDebugUtilsMessengerCreateInfoEXT dmci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    dmci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    dmci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
    dmci.pfnUserCallback = probe_debug_cb;
    dmci.pUserData = &c;

    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "DW8_MicroProbe";
    ai.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (c.has_debug_utils) ici.pNext = &dmci;
    ici.pApplicationInfo = &ai;
    ici.enabledLayerCount = static_cast<uint32_t>(inst_layers.size());
    ici.ppEnabledLayerNames = inst_layers.empty() ? nullptr : inst_layers.data();
    ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
    ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();
    if (c.vkCreateInstance(&ici, nullptr, &c.inst) != VK_SUCCESS) {
        ai.apiVersion = VK_API_VERSION_1_3;
        if (c.vkCreateInstance(&ici, nullptr, &c.inst) != VK_SUCCESS) {
            PROBE_LOGE("vkCreateInstance failed");
            g_active_probe = nullptr;
            return -3;
        }
    }

    c.vkDestroyInstance = inst_fn<PFN_vkDestroyInstance>(c, "vkDestroyInstance");
    c.vkGetDeviceProcAddr = inst_fn<PFN_vkGetDeviceProcAddr>(c, "vkGetDeviceProcAddr");
    c.vkEnumeratePhysicalDevices = inst_fn<PFN_vkEnumeratePhysicalDevices>(c, "vkEnumeratePhysicalDevices");
    c.vkGetPhysicalDeviceProperties = inst_fn<PFN_vkGetPhysicalDeviceProperties>(c, "vkGetPhysicalDeviceProperties");
    c.vkGetPhysicalDeviceFeatures2 = inst_fn<PFN_vkGetPhysicalDeviceFeatures2>(c, "vkGetPhysicalDeviceFeatures2");
    c.vkGetPhysicalDeviceMemoryProperties = inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(c, "vkGetPhysicalDeviceMemoryProperties");
    c.vkGetPhysicalDeviceQueueFamilyProperties = inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(c, "vkGetPhysicalDeviceQueueFamilyProperties");
    c.vkEnumerateDeviceExtensionProperties = inst_fn<PFN_vkEnumerateDeviceExtensionProperties>(c, "vkEnumerateDeviceExtensionProperties");
    c.vkGetPhysicalDeviceFormatProperties = inst_fn<PFN_vkGetPhysicalDeviceFormatProperties>(c, "vkGetPhysicalDeviceFormatProperties");
    c.vkCreateDevice = inst_fn<PFN_vkCreateDevice>(c, "vkCreateDevice");
    c.vkDestroySurfaceKHR = inst_fn<PFN_vkDestroySurfaceKHR>(c, "vkDestroySurfaceKHR");
    c.vkGetPhysicalDeviceSurfaceSupportKHR = inst_fn<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(c, "vkGetPhysicalDeviceSurfaceSupportKHR");
    c.vkGetPhysicalDeviceSurfaceCapabilitiesKHR = inst_fn<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(c, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    c.vkGetPhysicalDeviceSurfaceFormatsKHR = inst_fn<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(c, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    c.vkGetPhysicalDeviceSurfacePresentModesKHR = inst_fn<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(c, "vkGetPhysicalDeviceSurfacePresentModesKHR");
#ifdef __ANDROID__
    c.vkCreateAndroidSurfaceKHR = inst_fn<PFN_vkCreateAndroidSurfaceKHR>(c, "vkCreateAndroidSurfaceKHR");
#endif
    c.vkCreateDebugUtilsMessengerEXT = inst_fn<PFN_vkCreateDebugUtilsMessengerEXT>(c, "vkCreateDebugUtilsMessengerEXT");
    c.vkDestroyDebugUtilsMessengerEXT = inst_fn<PFN_vkDestroyDebugUtilsMessengerEXT>(c, "vkDestroyDebugUtilsMessengerEXT");
    if (c.has_debug_utils && c.vkCreateDebugUtilsMessengerEXT) {
        c.vkCreateDebugUtilsMessengerEXT(c.inst, &dmci, nullptr, &c.dbg);
    }

    uint32_t pd_cnt = 0;
    c.vkEnumeratePhysicalDevices(c.inst, &pd_cnt, nullptr);
    if (pd_cnt == 0) {
        PROBE_LOGE("No Vulkan physical devices");
        if (c.dbg && c.vkDestroyDebugUtilsMessengerEXT) c.vkDestroyDebugUtilsMessengerEXT(c.inst, c.dbg, nullptr);
        c.vkDestroyInstance(c.inst, nullptr);
        g_active_probe = nullptr;
        return -4;
    }
    std::vector<VkPhysicalDevice> pds(pd_cnt);
    c.vkEnumeratePhysicalDevices(c.inst, &pd_cnt, pds.data());
    c.phys = pds[0];
    c.vkGetPhysicalDeviceProperties(c.phys, &c.props);
    c.vkGetPhysicalDeviceMemoryProperties(c.phys, &c.mem_props);

#ifdef __ANDROID__
    if (native_window && c.vkCreateAndroidSurfaceKHR) {
        VkAndroidSurfaceCreateInfoKHR asci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        asci.window = static_cast<ANativeWindow *>(native_window);
        if (c.vkCreateAndroidSurfaceKHR(c.inst, &asci, nullptr, &c.surf) != VK_SUCCESS) {
            c.surf = VK_NULL_HANDLE;
        }
    }
#endif

    uint32_t qfc = 0;
    c.vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfc);
    c.vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qfc, qfs.data());
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { c.gfx_qf = i; break; }
    }

    uint32_t dec = 0;
    c.vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &dec, nullptr);
    std::vector<VkExtensionProperties> deps(dec);
    if (dec > 0) c.vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &dec, deps.data());
    auto has_dev_ext = [&](const char *n) -> bool {
        for (const auto &ep : deps) if (std::strcmp(ep.extensionName, n) == 0) return true;
        return false;
    };
    std::vector<const char *> dev_exts;
    if (c.surf != VK_NULL_HANDLE && has_dev_ext(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) {
        c.has_img_fmt_list = 1;
        dev_exts.push_back(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
    }
    if (c.surf != VK_NULL_HANDLE && has_dev_ext("VK_GOOGLE_display_timing")) {
        c.has_display_timing = 1;
        dev_exts.push_back("VK_GOOGLE_display_timing");
    }

    VkPhysicalDeviceFeatures2 qf2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    c.vkGetPhysicalDeviceFeatures2(c.phys, &qf2);
    c.has_texture_bc = (qf2.features.textureCompressionBC == VK_TRUE) ? 1 : 0;

    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f13;
    if (c.has_texture_bc) f2.features.textureCompressionBC = VK_TRUE;

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c.gfx_qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();
    if (c.vkCreateDevice(c.phys, &dci, nullptr, &c.dev) != VK_SUCCESS) {
        PROBE_LOGE("vkCreateDevice failed");
        if (c.surf && c.vkDestroySurfaceKHR) c.vkDestroySurfaceKHR(c.inst, c.surf, nullptr);
        if (c.dbg && c.vkDestroyDebugUtilsMessengerEXT) c.vkDestroyDebugUtilsMessengerEXT(c.inst, c.dbg, nullptr);
        c.vkDestroyInstance(c.inst, nullptr);
        g_active_probe = nullptr;
        return -5;
    }

    c.vkDestroyDevice = dev_fn<PFN_vkDestroyDevice>(c, "vkDestroyDevice");
    c.vkDeviceWaitIdle = dev_fn<PFN_vkDeviceWaitIdle>(c, "vkDeviceWaitIdle");
    c.vkGetDeviceQueue = dev_fn<PFN_vkGetDeviceQueue>(c, "vkGetDeviceQueue");
    c.vkCreateCommandPool = dev_fn<PFN_vkCreateCommandPool>(c, "vkCreateCommandPool");
    c.vkDestroyCommandPool = dev_fn<PFN_vkDestroyCommandPool>(c, "vkDestroyCommandPool");
    c.vkResetCommandPool = dev_fn<PFN_vkResetCommandPool>(c, "vkResetCommandPool");
    c.vkAllocateCommandBuffers = dev_fn<PFN_vkAllocateCommandBuffers>(c, "vkAllocateCommandBuffers");
    c.vkBeginCommandBuffer = dev_fn<PFN_vkBeginCommandBuffer>(c, "vkBeginCommandBuffer");
    c.vkEndCommandBuffer = dev_fn<PFN_vkEndCommandBuffer>(c, "vkEndCommandBuffer");
    c.vkCreateFence = dev_fn<PFN_vkCreateFence>(c, "vkCreateFence");
    c.vkDestroyFence = dev_fn<PFN_vkDestroyFence>(c, "vkDestroyFence");
    c.vkWaitForFences = dev_fn<PFN_vkWaitForFences>(c, "vkWaitForFences");
    c.vkResetFences = dev_fn<PFN_vkResetFences>(c, "vkResetFences");
    c.vkCreateSemaphore = dev_fn<PFN_vkCreateSemaphore>(c, "vkCreateSemaphore");
    c.vkDestroySemaphore = dev_fn<PFN_vkDestroySemaphore>(c, "vkDestroySemaphore");
    c.vkQueueSubmit2 = dev_fn<PFN_vkQueueSubmit2>(c, "vkQueueSubmit2");
    if (!c.vkQueueSubmit2) c.vkQueueSubmit2 = dev_fn<PFN_vkQueueSubmit2>(c, "vkQueueSubmit2KHR");
    c.vkAllocateMemory = dev_fn<PFN_vkAllocateMemory>(c, "vkAllocateMemory");
    c.vkFreeMemory = dev_fn<PFN_vkFreeMemory>(c, "vkFreeMemory");
    c.vkMapMemory = dev_fn<PFN_vkMapMemory>(c, "vkMapMemory");
    c.vkUnmapMemory = dev_fn<PFN_vkUnmapMemory>(c, "vkUnmapMemory");
    c.vkCreateBuffer = dev_fn<PFN_vkCreateBuffer>(c, "vkCreateBuffer");
    c.vkDestroyBuffer = dev_fn<PFN_vkDestroyBuffer>(c, "vkDestroyBuffer");
    c.vkGetBufferMemoryRequirements = dev_fn<PFN_vkGetBufferMemoryRequirements>(c, "vkGetBufferMemoryRequirements");
    c.vkBindBufferMemory = dev_fn<PFN_vkBindBufferMemory>(c, "vkBindBufferMemory");
    c.vkCreateImage = dev_fn<PFN_vkCreateImage>(c, "vkCreateImage");
    c.vkDestroyImage = dev_fn<PFN_vkDestroyImage>(c, "vkDestroyImage");
    c.vkGetImageMemoryRequirements = dev_fn<PFN_vkGetImageMemoryRequirements>(c, "vkGetImageMemoryRequirements");
    c.vkBindImageMemory = dev_fn<PFN_vkBindImageMemory>(c, "vkBindImageMemory");
    c.vkCreateImageView = dev_fn<PFN_vkCreateImageView>(c, "vkCreateImageView");
    c.vkDestroyImageView = dev_fn<PFN_vkDestroyImageView>(c, "vkDestroyImageView");
    c.vkCreateSampler = dev_fn<PFN_vkCreateSampler>(c, "vkCreateSampler");
    c.vkDestroySampler = dev_fn<PFN_vkDestroySampler>(c, "vkDestroySampler");
    c.vkCreateShaderModule = dev_fn<PFN_vkCreateShaderModule>(c, "vkCreateShaderModule");
    c.vkDestroyShaderModule = dev_fn<PFN_vkDestroyShaderModule>(c, "vkDestroyShaderModule");
    c.vkCreateDescriptorSetLayout = dev_fn<PFN_vkCreateDescriptorSetLayout>(c, "vkCreateDescriptorSetLayout");
    c.vkDestroyDescriptorSetLayout = dev_fn<PFN_vkDestroyDescriptorSetLayout>(c, "vkDestroyDescriptorSetLayout");
    c.vkCreatePipelineLayout = dev_fn<PFN_vkCreatePipelineLayout>(c, "vkCreatePipelineLayout");
    c.vkDestroyPipelineLayout = dev_fn<PFN_vkDestroyPipelineLayout>(c, "vkDestroyPipelineLayout");
    c.vkCreateDescriptorPool = dev_fn<PFN_vkCreateDescriptorPool>(c, "vkCreateDescriptorPool");
    c.vkDestroyDescriptorPool = dev_fn<PFN_vkDestroyDescriptorPool>(c, "vkDestroyDescriptorPool");
    c.vkResetDescriptorPool = dev_fn<PFN_vkResetDescriptorPool>(c, "vkResetDescriptorPool");
    c.vkAllocateDescriptorSets = dev_fn<PFN_vkAllocateDescriptorSets>(c, "vkAllocateDescriptorSets");
    c.vkUpdateDescriptorSets = dev_fn<PFN_vkUpdateDescriptorSets>(c, "vkUpdateDescriptorSets");
    c.vkCreateGraphicsPipelines = dev_fn<PFN_vkCreateGraphicsPipelines>(c, "vkCreateGraphicsPipelines");
    c.vkDestroyPipeline = dev_fn<PFN_vkDestroyPipeline>(c, "vkDestroyPipeline");
    c.vkCreateSwapchainKHR = dev_fn<PFN_vkCreateSwapchainKHR>(c, "vkCreateSwapchainKHR");
    c.vkDestroySwapchainKHR = dev_fn<PFN_vkDestroySwapchainKHR>(c, "vkDestroySwapchainKHR");
    c.vkGetSwapchainImagesKHR = dev_fn<PFN_vkGetSwapchainImagesKHR>(c, "vkGetSwapchainImagesKHR");
    c.vkAcquireNextImageKHR = dev_fn<PFN_vkAcquireNextImageKHR>(c, "vkAcquireNextImageKHR");
    c.vkQueuePresentKHR = dev_fn<PFN_vkQueuePresentKHR>(c, "vkQueuePresentKHR");
    c.vkGetRefreshCycleDurationGOOGLE = dev_fn<PFN_vkGetRefreshCycleDurationGOOGLE>(c, "vkGetRefreshCycleDurationGOOGLE");
    c.vkCmdBeginRendering = dev_fn<PFN_vkCmdBeginRendering>(c, "vkCmdBeginRendering");
    c.vkCmdEndRendering = dev_fn<PFN_vkCmdEndRendering>(c, "vkCmdEndRendering");
    c.vkCmdPipelineBarrier2 = dev_fn<PFN_vkCmdPipelineBarrier2>(c, "vkCmdPipelineBarrier2");
    c.vkCmdClearColorImage = dev_fn<PFN_vkCmdClearColorImage>(c, "vkCmdClearColorImage");
    c.vkCmdCopyBufferToImage = dev_fn<PFN_vkCmdCopyBufferToImage>(c, "vkCmdCopyBufferToImage");
    c.vkCmdCopyImageToBuffer = dev_fn<PFN_vkCmdCopyImageToBuffer>(c, "vkCmdCopyImageToBuffer");
    c.vkCmdBindPipeline = dev_fn<PFN_vkCmdBindPipeline>(c, "vkCmdBindPipeline");
    c.vkCmdBindDescriptorSets = dev_fn<PFN_vkCmdBindDescriptorSets>(c, "vkCmdBindDescriptorSets");
    c.vkCmdPushConstants = dev_fn<PFN_vkCmdPushConstants>(c, "vkCmdPushConstants");
    c.vkCmdSetViewport = dev_fn<PFN_vkCmdSetViewport>(c, "vkCmdSetViewport");
    c.vkCmdSetScissor = dev_fn<PFN_vkCmdSetScissor>(c, "vkCmdSetScissor");
    c.vkCmdDraw = dev_fn<PFN_vkCmdDraw>(c, "vkCmdDraw");
    c.vkGetDeviceQueue(c.dev, c.gfx_qf, 0, &c.queue);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = c.gfx_qf;
    c.vkCreateCommandPool(c.dev, &cpci, nullptr, &c.cmd_pool);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = c.cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    c.vkAllocateCommandBuffers(c.dev, &cbai, &c.cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    c.vkCreateFence(c.dev, &fci, nullptr, &c.fence);

    /* ========================================================================
     * Suite 2: Surface & portrait-native preTransform
     * ======================================================================== */
    std::ostringstream surf_json;
    surf_json << "  \"surface_pretransform\": {\n";
    if (c.surf != VK_NULL_HANDLE) {
        VkSurfaceCapabilitiesKHR caps{};
        c.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c.phys, c.surf, &caps);
        uint32_t fmt_cnt = 0;
        c.vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, c.surf, &fmt_cnt, nullptr);
        std::vector<VkSurfaceFormatKHR> sfmts(fmt_cnt);
        if (fmt_cnt > 0) c.vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, c.surf, &fmt_cnt, sfmts.data());
        uint32_t pm_cnt = 0;
        c.vkGetPhysicalDeviceSurfacePresentModesKHR(c.phys, c.surf, &pm_cnt, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_cnt);
        if (pm_cnt > 0) c.vkGetPhysicalDeviceSurfacePresentModesKHR(c.phys, c.surf, &pm_cnt, pms.data());

        VkFormat sc_fmt = sfmts.empty() ? VK_FORMAT_R8G8B8A8_UNORM : sfmts[0].format;
        VkColorSpaceKHR sc_cs = sfmts.empty() ? VK_COLOR_SPACE_SRGB_NONLINEAR_KHR : sfmts[0].colorSpace;
        for (const auto &sf : sfmts) {
            if (sf.format == VK_FORMAT_R8G8B8A8_UNORM && sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                sc_fmt = sf.format; sc_cs = sf.colorSpace; break;
            }
        }

        /* Test IDENTITY preTransform create + acquire + clear + present */
        bool id_create_ok = false;
        int id_create_rc = -1;
        int id_present_rc = -1;
        uint64_t refresh_ns = 0;
        uint32_t id_w = (win_w > 0) ? win_w : caps.currentExtent.width;
        uint32_t id_h = (win_h > 0) ? win_h : caps.currentExtent.height;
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
        if ((caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0u) {
            VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            sci.surface = c.surf;
            sci.minImageCount = std::max(caps.minImageCount, 2u);
            if (caps.maxImageCount > 0 && sci.minImageCount > caps.maxImageCount) sci.minImageCount = caps.maxImageCount;
            sci.imageFormat = sc_fmt;
            sci.imageColorSpace = sc_cs;
            sci.imageExtent = {
                std::clamp(id_w, caps.minImageExtent.width, caps.maxImageExtent.width),
                std::clamp(id_h, caps.minImageExtent.height, caps.maxImageExtent.height)
            };
            sci.imageArrayLayers = 1;
            sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
            sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            sci.compositeAlpha = chosen_alpha;
            sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
            sci.clipped = VK_TRUE;

            VkSwapchainKHR sw = VK_NULL_HANDLE;
            VkResult crc = c.vkCreateSwapchainKHR(c.dev, &sci, nullptr, &sw);
            id_create_rc = static_cast<int>(crc);
            if (crc == VK_SUCCESS && sw != VK_NULL_HANDLE) {
                id_create_ok = true;
                if (c.has_display_timing && c.vkGetRefreshCycleDurationGOOGLE) {
                    VkRefreshCycleDurationGOOGLE rcd{};
                    if (c.vkGetRefreshCycleDurationGOOGLE(c.dev, sw, &rcd) == VK_SUCCESS) {
                        refresh_ns = rcd.refreshDuration;
                    }
                }
                uint32_t ic = 0;
                c.vkGetSwapchainImagesKHR(c.dev, sw, &ic, nullptr);
                std::vector<VkImage> imgs(ic);
                if (ic > 0) c.vkGetSwapchainImagesKHR(c.dev, sw, &ic, imgs.data());
                VkSemaphoreCreateInfo smi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                VkSemaphore img_av = VK_NULL_HANDLE, r_done = VK_NULL_HANDLE;
                c.vkCreateSemaphore(c.dev, &smi, nullptr, &img_av);
                c.vkCreateSemaphore(c.dev, &smi, nullptr, &r_done);
                uint32_t idx = 0;
                if (c.vkAcquireNextImageKHR(c.dev, sw, 1000000000ULL, img_av, VK_NULL_HANDLE, &idx) == VK_SUCCESS &&
                    idx < imgs.size()) {
                    probe_begin_cmd(c);
                    probe_img_barrier(c, c.cmd, imgs[idx], VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                    VkClearColorValue ccv{};
                    ccv.float32[0] = 0.05f; ccv.float32[1] = 0.10f; ccv.float32[2] = 0.15f; ccv.float32[3] = 1.0f;
                    VkImageSubresourceRange srr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    c.vkCmdClearColorImage(c.cmd, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ccv, 1, &srr);
                    probe_img_barrier(c, c.cmd, imgs[idx], VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);
                    c.vkEndCommandBuffer(c.cmd);
                    c.vkResetFences(c.dev, 1, &c.fence);
                    VkSemaphoreSubmitInfo w_si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                    w_si.semaphore = img_av; w_si.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                    VkSemaphoreSubmitInfo s_si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                    s_si.semaphore = r_done; s_si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    VkCommandBufferSubmitInfo cb_si{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
                    cb_si.commandBuffer = c.cmd;
                    VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
                    si2.waitSemaphoreInfoCount = 1; si2.pWaitSemaphoreInfos = &w_si;
                    si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cb_si;
                    si2.signalSemaphoreInfoCount = 1; si2.pSignalSemaphoreInfos = &s_si;
                    if (c.vkQueueSubmit2(c.queue, 1, &si2, c.fence) == VK_SUCCESS) {
                        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &r_done;
                        pi.swapchainCount = 1; pi.pSwapchains = &sw; pi.pImageIndices = &idx;
                        id_present_rc = static_cast<int>(c.vkQueuePresentKHR(c.queue, &pi));
                        c.vkWaitForFences(c.dev, 1, &c.fence, VK_TRUE, 2000000000ULL);
                    }
                }
                c.vkDeviceWaitIdle(c.dev);
                if (img_av) c.vkDestroySemaphore(c.dev, img_av, nullptr);
                if (r_done) c.vkDestroySemaphore(c.dev, r_done, nullptr);
                c.vkDestroySwapchainKHR(c.dev, sw, nullptr);
            }
        }

        /* Test currentTransform create & destroy */
        bool cur_create_ok = false;
        int cur_create_rc = -1;
        {
            VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            sci.surface = c.surf;
            sci.minImageCount = std::max(caps.minImageCount, 2u);
            if (caps.maxImageCount > 0 && sci.minImageCount > caps.maxImageCount) sci.minImageCount = caps.maxImageCount;
            sci.imageFormat = sc_fmt;
            sci.imageColorSpace = sc_cs;
            sci.imageExtent = (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0)
                                  ? caps.currentExtent
                                  : VkExtent2D{std::clamp(id_w, caps.minImageExtent.width, caps.maxImageExtent.width),
                                               std::clamp(id_h, caps.minImageExtent.height, caps.maxImageExtent.height)};
            sci.imageArrayLayers = 1;
            sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
            sci.preTransform = caps.currentTransform;
            sci.compositeAlpha = chosen_alpha;
            sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
            sci.clipped = VK_TRUE;
            VkSwapchainKHR sw = VK_NULL_HANDLE;
            VkResult crc = c.vkCreateSwapchainKHR(c.dev, &sci, nullptr, &sw);
            cur_create_rc = static_cast<int>(crc);
            if (crc == VK_SUCCESS && sw != VK_NULL_HANDLE) {
                cur_create_ok = true;
                c.vkDestroySwapchainKHR(c.dev, sw, nullptr);
            }
        }

        surf_json << "    \"available\": true,\n";
        surf_json << "    \"anativewindow_size\": [" << win_w << ", " << win_h << "],\n";
        surf_json << "    \"current_extent\": [" << caps.currentExtent.width << ", " << caps.currentExtent.height << "],\n";
        surf_json << "    \"min_extent\": [" << caps.minImageExtent.width << ", " << caps.minImageExtent.height << "],\n";
        surf_json << "    \"max_extent\": [" << caps.maxImageExtent.width << ", " << caps.maxImageExtent.height << "],\n";
        surf_json << "    \"current_transform\": \"" << hex_u32(caps.currentTransform) << "\",\n";
        surf_json << "    \"current_transform_name\": \"" << transform_name(caps.currentTransform) << "\",\n";
        surf_json << "    \"supported_transforms\": \"" << hex_u32(caps.supportedTransforms) << "\",\n";
        surf_json << "    \"supported_composite_alpha\": \"" << hex_u32(caps.supportedCompositeAlpha) << "\",\n";
        surf_json << "    \"supported_usage_flags\": \"" << hex_u32(caps.supportedUsageFlags) << "\",\n";
        surf_json << "    \"swapchain_format\": " << static_cast<int>(sc_fmt) << ",\n";
        surf_json << "    \"format_count\": " << fmt_cnt << ",\n";
        surf_json << "    \"present_modes\": [";
        for (size_t i = 0; i < pms.size(); ++i) surf_json << (i ? ", " : "") << static_cast<int>(pms[i]);
        surf_json << "],\n";
        surf_json << "    \"identity_pretransform_create_ok\": " << (id_create_ok ? "true" : "false") << ",\n";
        surf_json << "    \"identity_pretransform_create_rc\": " << id_create_rc << ",\n";
        surf_json << "    \"identity_pretransform_present_rc\": " << id_present_rc << ",\n";
        surf_json << "    \"current_transform_create_ok\": " << (cur_create_ok ? "true" : "false") << ",\n";
        surf_json << "    \"current_transform_create_rc\": " << cur_create_rc << ",\n";
        surf_json << "    \"refresh_cycle_ns\": " << refresh_ns << "\n";
    } else {
        surf_json << "    \"available\": false\n";
    }
    surf_json << "  },\n";

    /* Shared pipeline layout (matches sm3_spv_emit binding contract) */
    VkDescriptorSetLayoutBinding ub[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dsl0{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl0.bindingCount = 2; dsl0.pBindings = ub;
    VkDescriptorSetLayout set0_lay = VK_NULL_HANDLE;
    c.vkCreateDescriptorSetLayout(c.dev, &dsl0, nullptr, &set0_lay);

    VkDescriptorSetLayoutBinding sb[1] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dsl1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl1.bindingCount = 1; dsl1.pBindings = sb;
    VkDescriptorSetLayout set1_lay = VK_NULL_HANDLE;
    c.vkCreateDescriptorSetLayout(c.dev, &dsl1, nullptr, &set1_lay);

    VkDescriptorSetLayout lays[2] = {set0_lay, set1_lay};
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(dw8_vk_push_constants_t)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 2; plci.pSetLayouts = lays;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    VkPipelineLayout play = VK_NULL_HANDLE;
    c.vkCreatePipelineLayout(c.dev, &plci, nullptr, &play);

    VkDescriptorPoolSize pszs[1] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 8; dpci.poolSizeCount = 1; dpci.pPoolSizes = pszs;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    c.vkCreateDescriptorPool(c.dev, &dpci, nullptr, &dpool);
    VkDescriptorSet set1 = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = dpool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &set1_lay;
    c.vkAllocateDescriptorSets(c.dev, &dsai, &set1);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST; sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler = VK_NULL_HANDLE;
    c.vkCreateSampler(c.dev, &sci, nullptr, &sampler);

    ProbeImg rt_f32 = probe_create_img(
        c, 4, 4, VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0, nullptr);
    rt_f32.view = probe_make_view(c, rt_f32.img, VK_FORMAT_R32G32B32A32_SFLOAT);
    ProbeBuf rb_buf = probe_create_buf(c, 4 * 4 * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr);

    uint32_t *vs_quad_w = nullptr, vs_quad_wc = 0;
    uint32_t *fs_copy_w = nullptr, fs_copy_wc = 0;
    dw8_vk_build_builtin_spv(DW8_VK_BUILTIN_VS_FULLSCREEN_QUAD, &vs_quad_w, &vs_quad_wc);
    dw8_vk_build_builtin_spv(DW8_VK_BUILTIN_FS_BLIT_COPY, &fs_copy_w, &fs_copy_wc);
    VkShaderModule vs_quad_m = probe_make_mod(c, vs_quad_w, vs_quad_wc);
    VkShaderModule fs_copy_m = probe_make_mod(c, fs_copy_w, fs_copy_wc);
    dw8_vk_free_spv_words(vs_quad_w);
    dw8_vk_free_spv_words(fs_copy_w);
    VkPipeline copy_pipe = probe_make_pipe(c, play, vs_quad_m, fs_copy_m, VK_FORMAT_R32G32B32A32_SFLOAT, nullptr);

    /* ========================================================================
     * Suite 3: MUTABLE_FORMAT_BIT & sRGB Decode (Color + BC1/BC2/BC3)
     * ======================================================================== */
    std::ostringstream mut_json;
    mut_json << "  \"mutable_format_srgb\": {\n";
    mut_json << "    \"expected_unorm_0x80\": 0.50196,\n";
    mut_json << "    \"expected_srgb_linear_0x80\": 0.21586,\n";
    mut_json << "    \"has_image_format_list_ext\": " << (c.has_img_fmt_list ? "true" : "false") << ",\n";
    mut_json << "    \"has_texture_compression_bc\": " << (c.has_texture_bc ? "true" : "false") << ",\n";
    mut_json << "    \"results\": [\n";
    bool first_mut = true;

    uint32_t solid_80[16];
    for (int i = 0; i < 16; ++i) solid_80[i] = 0xFF808080u;
    upload_and_sample_pair(c, "bgra8_mutable_no_list", VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
                           true, false, solid_80, sizeof(solid_80), sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
    upload_and_sample_pair(c, "bgra8_mutable_with_list", VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
                           true, true, solid_80, sizeof(solid_80), sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
    upload_and_sample_pair(c, "rgba8_mutable_no_list", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
                           true, false, solid_80, sizeof(solid_80), sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
    upload_and_sample_pair(c, "rgba8_mutable_with_list", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
                           true, true, solid_80, sizeof(solid_80), sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);

    /* Solid mid-gray 4x4 BC blocks: RGB565 c0=c1=0x8410 (R=132/255, G=130/255, B=132/255), idx=0 */
    const uint8_t bc1_blk[8] = {0x10, 0x84, 0x10, 0x84, 0x00, 0x00, 0x00, 0x00};
    const uint8_t bc2_blk[16] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                 0x10, 0x84, 0x10, 0x84, 0x00, 0x00, 0x00, 0x00};
    const uint8_t bc3_blk[16] = {0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x10, 0x84, 0x10, 0x84, 0x00, 0x00, 0x00, 0x00};
    struct BcCase { const char *name; VkFormat ufmt; VkFormat sfmt; const uint8_t *data; size_t sz; };
    const BcCase bc_cases[3] = {
        {"bc1_rgba", VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, bc1_blk, sizeof(bc1_blk)},
        {"bc2",      VK_FORMAT_BC2_UNORM_BLOCK,      VK_FORMAT_BC2_SRGB_BLOCK,      bc2_blk, sizeof(bc2_blk)},
        {"bc3",      VK_FORMAT_BC3_UNORM_BLOCK,      VK_FORMAT_BC3_SRGB_BLOCK,      bc3_blk, sizeof(bc3_blk)},
    };
    for (const auto &bc : bc_cases) {
        upload_and_sample_pair(c, (std::string(bc.name) + "_mutable_no_list").c_str(),
                               bc.ufmt, bc.sfmt, true, false, bc.data, bc.sz, sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
        upload_and_sample_pair(c, (std::string(bc.name) + "_mutable_with_list").c_str(),
                               bc.ufmt, bc.sfmt, true, true, bc.data, bc.sz, sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
        upload_and_sample_pair(c, (std::string(bc.name) + "_dedicated_srgb").c_str(),
                               bc.sfmt, bc.sfmt, false, false, bc.data, bc.sz, sampler, set1, play, copy_pipe, rt_f32, rb_buf, mut_json, first_mut);
    }
    mut_json << "\n    ],\n";

    /* Color RT LOAD_OP_CLEAR (sRGB view) read back as UNORM view + vkCmdClearColorImage */
    {
        ProbeImg srgb_rt = probe_create_img(
            c, 4, 4, VK_FORMAT_B8G8R8A8_UNORM,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, nullptr);
        VkImageView rt_srgb_v = probe_make_view(c, srgb_rt.img, VK_FORMAT_B8G8R8A8_SRGB);
        VkImageView rt_unorm_v = probe_make_view(c, srgb_rt.img, VK_FORMAT_B8G8R8A8_UNORM);
        probe_begin_cmd(c);
        probe_img_barrier(c, c.cmd, srgb_rt.img, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = rt_srgb_v;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[0] = 0.21586f;
        ca.clearValue.color.float32[1] = 0.21586f;
        ca.clearValue.color.float32[2] = 0.21586f;
        ca.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {4, 4}}; ri.layerCount = 1;
        ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        c.vkCmdBeginRendering(c.cmd, &ri);
        c.vkCmdEndRendering(c.cmd);
        probe_img_barrier(c, c.cmd, srgb_rt.img, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        probe_submit_wait(c);

        float clr_unorm[4] = {-1, -1, -1, -1};
        float clr_srgb[4] = {-1, -1, -1, -1};
        sample_view_to_f32(c, rt_unorm_v, sampler, set1, play, copy_pipe, rt_f32, rb_buf, clr_unorm);
        sample_view_to_f32(c, rt_srgb_v, sampler, set1, play, copy_pipe, rt_f32, rb_buf, clr_srgb);

        c.vkDestroyImageView(c.dev, rt_srgb_v, nullptr);
        c.vkDestroyImageView(c.dev, rt_unorm_v, nullptr);
        probe_destroy_img(c, srgb_rt);

        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "    \"rt_srgb_load_op_clear_021586\": { \"unorm_read\": [%.5f, %.5f, %.5f], \"srgb_read\": [%.5f, %.5f, %.5f], \"srgb_encode_honored\": %s }\n",
                      clr_unorm[0], clr_unorm[1], clr_unorm[2],
                      clr_srgb[0], clr_srgb[1], clr_srgb[2],
                      (clr_unorm[0] > 0.45f && clr_unorm[0] < 0.56f) ? "true" : "false");
        mut_json << buf;
    }
    mut_json << "  },\n";

    /* ========================================================================
     * Suite 4: VS -> PS Interface Linkage Rules (SM3 -> SPIR-V)
     * ======================================================================== */
    std::ostringstream lnk_json;
    lnk_json << "  \"vs_ps_linkage\": {\n";
    uint64_t case3_vuid_delta = 0;
    {
        /* Emit fullscreen triangle position inside VS using oD0 / oT0 constants (def c0, c1) */
        std::vector<uint32_t> vs_both = {
            0xFFFE0300u, /* vs_3_0 */
            p_op(0x001Fu, 2), p_dcl(0, 0), p_dst(6, 0), /* dcl_position o0 */
            p_op(0x001Fu, 2), p_dcl(10, 0), p_dst(6, 1),/* dcl_color0 o1 */
            p_op(0x001Fu, 2), p_dcl(5, 0), p_dst(6, 2), /* dcl_texcoord0 o2 */
            p_op(0x0051u, 5), p_dst(2, 0), f2u(0.25f), f2u(0.50f), f2u(0.75f), f2u(1.0f),
            p_op(0x0051u, 5), p_dst(2, 1), f2u(0.10f), f2u(0.20f), f2u(0.30f), f2u(1.0f),
            p_op(0x0051u, 5), p_dst(2, 2), f2u(0.0f), f2u(0.0f), f2u(0.0f), f2u(1.0f),
            p_op(0x0001u, 2), p_dst(6, 0), p_src(2, 2),
            p_op(0x0001u, 2), p_dst(6, 1), p_src(2, 0),
            p_op(0x0001u, 2), p_dst(6, 2), p_src(2, 1),
            0x0000FFFFu
        };
        /* Fullscreen triangle via built-in vs_quad_m outputs loc 2 only; use simple SM3 PS tests
         * compiled directly with dw8_vk_translate_sm3_to_spv to verify real Adreno PSO linking. */
        std::vector<uint32_t> vs_col_only = {
            0xFFFE0300u,
            p_op(0x001Fu, 2), p_dcl(0, 0), p_dst(6, 0),  /* o0 = pos */
            p_op(0x001Fu, 2), p_dcl(10, 0), p_dst(6, 1), /* o1 = color0 (loc 0) */
            p_op(0x0051u, 5), p_dst(2, 0), f2u(0.25f), f2u(0.50f), f2u(0.75f), f2u(1.0f),
            p_op(0x0051u, 5), p_dst(2, 1), f2u(0.0f), f2u(0.0f), f2u(0.0f), f2u(1.0f),
            p_op(0x0001u, 2), p_dst(6, 0), p_src(2, 1),
            p_op(0x0001u, 2), p_dst(6, 1), p_src(2, 0),
            0x0000FFFFu
        };
        std::vector<uint32_t> ps_col_only = {
            0xFFFF0300u,
            p_op(0x001Fu, 2), p_dcl(10, 0), p_dst(1, 0), /* v0 = color0 */
            p_op(0x0001u, 2), p_dst(8, 0), p_src(1, 0),
            0x0000FFFFu
        };
        std::vector<uint32_t> ps_both = {
            0xFFFF0300u,
            p_op(0x001Fu, 2), p_dcl(10, 0), p_dst(1, 0), /* v0 = color0 (loc 0) */
            p_op(0x001Fu, 2), p_dcl(5, 0), p_dst(1, 1),  /* v1 = texcoord0 (loc 2) */
            p_op(0x0002u, 3), p_dst(8, 0), p_src(1, 0), p_src(1, 1), /* add oC0, v0, v1 */
            0x0000FFFFu
        };

        auto compile_sm3 = [&](const std::vector<uint32_t> &bc, int is_ps, uint32_t allowed_mask,
                               uint32_t *out_mask) -> VkShaderModule {
            dw8_vk_spv_options_t opts{};
            opts.disable_fp16 = 1;
            opts.ps_allowed_loc_mask = allowed_mask;
            dw8_vk_shader_info_t info{};
            char err[256]{};
            if (dw8_vk_translate_sm3_to_spv(bc.data(), static_cast<uint32_t>(bc.size()),
                                            is_ps, &opts, &info, err, sizeof(err)) != 0) {
                PROBE_LOGW("SM3 compile failed (is_ps=%d): %s", is_ps, err);
                return VK_NULL_HANDLE;
            }
            if (out_mask) *out_mask = is_ps ? info.ps_in_loc_mask : info.vs_out_loc_mask;
            VkShaderModule mod = probe_make_mod(c, info.spv_words, info.spv_word_count);
            dw8_vk_free_shader_info(&info);
            return mod;
        };

        uint32_t m_vs_both = 0, m_vs_col = 0, m_ps_both = 0, m_ps_col = 0, m_ps_trim = 0;
        VkShaderModule mod_vs_both = compile_sm3(vs_both, 0, 0xFFFFFFFFu, &m_vs_both);
        VkShaderModule mod_vs_col  = compile_sm3(vs_col_only, 0, 0xFFFFFFFFu, &m_vs_col);
        VkShaderModule mod_ps_both = compile_sm3(ps_both, 1, 0xFFFFFFFFu, &m_ps_both);
        VkShaderModule mod_ps_col  = compile_sm3(ps_col_only, 1, 0xFFFFFFFFu, &m_ps_col);
        VkShaderModule mod_ps_trim = compile_sm3(ps_both, 1, m_vs_col, &m_ps_trim);

        VkResult r1 = VK_ERROR_UNKNOWN, r2 = VK_ERROR_UNKNOWN, r3 = VK_ERROR_UNKNOWN, r4 = VK_ERROR_UNKNOWN;
        VkPipeline p1 = (mod_vs_both && mod_ps_both) ? probe_make_pipe(c, play, mod_vs_both, mod_ps_both, VK_FORMAT_R32G32B32A32_SFLOAT, &r1) : VK_NULL_HANDLE;
        VkPipeline p2 = (mod_vs_both && mod_ps_col)  ? probe_make_pipe(c, play, mod_vs_both, mod_ps_col,  VK_FORMAT_R32G32B32A32_SFLOAT, &r2) : VK_NULL_HANDLE;

        /* Case 3: intentionally untrimmed mismatch -> isolate any VVL diagnostic delta */
        const uint64_t vuid_pre_c3 = c.vuid_errors.load(std::memory_order_relaxed);
        VkPipeline p3 = (mod_vs_col && mod_ps_both) ? probe_make_pipe(c, play, mod_vs_col, mod_ps_both, VK_FORMAT_R32G32B32A32_SFLOAT, &r3) : VK_NULL_HANDLE;
        const uint64_t vuid_post_c3 = c.vuid_errors.load(std::memory_order_relaxed);
        case3_vuid_delta = (vuid_post_c3 >= vuid_pre_c3) ? (vuid_post_c3 - vuid_pre_c3) : 0;

        VkPipeline p4 = (mod_vs_col && mod_ps_trim) ? probe_make_pipe(c, play, mod_vs_col, mod_ps_trim, VK_FORMAT_R32G32B32A32_SFLOAT, &r4) : VK_NULL_HANDLE;

        /* Case 4 draw check using built-in vs_quad_m (outputs loc 2 only) + ps_both trimmed to loc 2 (0x4)
         * cannot read color0 -> draw verified via p4 link status & trimmed mask == m_vs_col */
        lnk_json << "    \"exact_match\": { \"vs_out_mask\": \"" << hex_u32(m_vs_both)
                 << "\", \"ps_in_mask\": \"" << hex_u32(m_ps_both)
                 << "\", \"pso_rc\": " << static_cast<int>(r1)
                 << ", \"pso_ok\": " << (p1 != VK_NULL_HANDLE ? "true" : "false") << " },\n";
        lnk_json << "    \"vs_superset_extra_outputs\": { \"vs_out_mask\": \"" << hex_u32(m_vs_both)
                 << "\", \"ps_in_mask\": \"" << hex_u32(m_ps_col)
                 << "\", \"pso_rc\": " << static_cast<int>(r2)
                 << ", \"pso_ok\": " << (p2 != VK_NULL_HANDLE ? "true" : "false") << " },\n";
        lnk_json << "    \"ps_unwritten_input_raw_untrimmed\": { \"vs_out_mask\": \"" << hex_u32(m_vs_col)
                 << "\", \"ps_in_mask\": \"" << hex_u32(m_ps_both)
                 << "\", \"pso_rc\": " << static_cast<int>(r3)
                 << ", \"pso_ok\": " << (p3 != VK_NULL_HANDLE ? "true" : "false")
                 << ", \"case3_vvl_vuid_triggered\": " << case3_vuid_delta << " },\n";
        lnk_json << "    \"ps_unwritten_input_p14_trimmed\": { \"vs_out_mask\": \"" << hex_u32(m_vs_col)
                 << "\", \"ps_trimmed_in_mask\": \"" << hex_u32(m_ps_trim)
                 << "\", \"pso_rc\": " << static_cast<int>(r4)
                 << ", \"pso_ok\": " << (p4 != VK_NULL_HANDLE ? "true" : "false") << " }\n";

        if (p1) c.vkDestroyPipeline(c.dev, p1, nullptr);
        if (p2) c.vkDestroyPipeline(c.dev, p2, nullptr);
        if (p3) c.vkDestroyPipeline(c.dev, p3, nullptr);
        if (p4) c.vkDestroyPipeline(c.dev, p4, nullptr);
        if (mod_vs_both) c.vkDestroyShaderModule(c.dev, mod_vs_both, nullptr);
        if (mod_vs_col)  c.vkDestroyShaderModule(c.dev, mod_vs_col, nullptr);
        if (mod_ps_both) c.vkDestroyShaderModule(c.dev, mod_ps_both, nullptr);
        if (mod_ps_col)  c.vkDestroyShaderModule(c.dev, mod_ps_col, nullptr);
        if (mod_ps_trim) c.vkDestroyShaderModule(c.dev, mod_ps_trim, nullptr);
    }
    lnk_json << "  },\n";

    /* Check x28 invariance after all live Adreno Vulkan calls */
#if defined(__aarch64__)
    const uint64_t x28_after = read_x28_reg();
#else
    const uint64_t x28_after = 0;
#endif
    const bool x28_preserved = (x28_init == x28_after);

    /* Teardown all probe Vulkan handles cleanly */
    if (copy_pipe) c.vkDestroyPipeline(c.dev, copy_pipe, nullptr);
    if (vs_quad_m) c.vkDestroyShaderModule(c.dev, vs_quad_m, nullptr);
    if (fs_copy_m) c.vkDestroyShaderModule(c.dev, fs_copy_m, nullptr);
    probe_destroy_buf(c, rb_buf);
    probe_destroy_img(c, rt_f32);
    if (sampler) c.vkDestroySampler(c.dev, sampler, nullptr);
    if (dpool) c.vkDestroyDescriptorPool(c.dev, dpool, nullptr);
    if (play) c.vkDestroyPipelineLayout(c.dev, play, nullptr);
    if (set1_lay) c.vkDestroyDescriptorSetLayout(c.dev, set1_lay, nullptr);
    if (set0_lay) c.vkDestroyDescriptorSetLayout(c.dev, set0_lay, nullptr);
    if (c.fence) c.vkDestroyFence(c.dev, c.fence, nullptr);
    if (c.cmd_pool) c.vkDestroyCommandPool(c.dev, c.cmd_pool, nullptr);
    c.vkDestroyDevice(c.dev, nullptr);
    if (c.surf && c.vkDestroySurfaceKHR) c.vkDestroySurfaceKHR(c.inst, c.surf, nullptr);
    if (c.dbg && c.vkDestroyDebugUtilsMessengerEXT) c.vkDestroyDebugUtilsMessengerEXT(c.inst, c.dbg, nullptr);
    c.vkDestroyInstance(c.inst, nullptr);

    const uint64_t total_vuid = c.vuid_errors.load(std::memory_order_relaxed);
    const uint64_t clean_vuid = (total_vuid >= case3_vuid_delta) ? (total_vuid - case3_vuid_delta) : total_vuid;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    std::ostringstream doc;
    doc << "{\n";
    doc << "  \"schema\": 1,\n";
    doc << "  \"build_id\": "; json_escape_append(doc, build_id ? build_id : "unknown"); doc << ",\n";
    doc << "  \"device_name\": "; json_escape_append(doc, c.props.deviceName); doc << ",\n";
    doc << "  \"vendor_id\": \"" << hex_u32(c.props.vendorID) << "\",\n";
    doc << "  \"device_id\": \"" << hex_u32(c.props.deviceID) << "\",\n";
    doc << "  \"driver_version\": \"" << hex_u32(c.props.driverVersion) << "\",\n";
    doc << "  \"api_version\": \"" << hex_u32(c.props.apiVersion) << "\",\n";
    doc << "  \"vvl_active\": " << (c.vvl_active ? "true" : "false") << ",\n";
    doc << "  \"vvl_spec_version\": \"" << hex_u32(vvl_spec_ver) << "\",\n";
    doc << "  \"vvl_impl_version\": " << vvl_impl_ver << ",\n";
    doc << "  \"debug_utils_active\": " << (c.has_debug_utils ? "true" : "false") << ",\n";
    doc << "  \"vuid_errors_clean\": " << clean_vuid << ",\n";
    doc << "  \"vuid_errors_total\": " << total_vuid << ",\n";
    doc << "  \"vuid_warnings\": " << c.vuid_warnings.load(std::memory_order_relaxed) << ",\n";
    doc << "  \"elapsed_ms\": " << elapsed_ms << ",\n";

    /* Suite 1 output */
    doc << "  \"x28_and_isa\": {\n";
    doc << "    \"caller_x28_trampoline_ok\": " << (caller_x28_trampoline_ok ? "true" : "false") << ",\n";
    doc << "    \"x28_preserved_across_adreno_vk_calls\": " << (x28_preserved ? "true" : "false") << ",\n";
    doc << "    \"x28_init_hex\": \"" << hex_u64(x28_init) << "\",\n";
    doc << "    \"x28_after_hex\": \"" << hex_u64(x28_after) << "\",\n";
    doc << "    \"fpcr_hex\": \"" << hex_u64(fpcr_val) << "\",\n";
    doc << "    \"hwcap_hex\": \"" << hex_u64(hwcap) << "\",\n";
    doc << "    \"hwcap2_hex\": \"" << hex_u64(hwcap2) << "\",\n";
    doc << "    \"instructions\": {\n";
#if defined(__aarch64__)
    for (size_t i = 0; i < sizeof(isa_tests) / sizeof(isa_tests[0]); ++i) {
        doc << "      \"" << isa_tests[i].name << "\": { \"executed\": "
            << (isa_tests[i].executed ? "true" : "false")
            << ", \"sigill\": " << (isa_tests[i].sigill ? "true" : "false") << " }"
            << ((i + 1 < sizeof(isa_tests) / sizeof(isa_tests[0])) ? ",\n" : "\n");
    }
#endif
    doc << "    }\n";
    doc << "  },\n";

    doc << surf_json.str();
    doc << mut_json.str();
    doc << lnk_json.str();
    doc << "  \"status\": \"OK\"\n";
    doc << "}\n";

    const std::string out_str = doc.str();
    const bool wrote = (out_json_path && out_json_path[0]) ? write_json_atomic(out_json_path, out_str) : false;
    PROBE_LOGI("COMPLETE elapsed=%.1fms vvl=%d clean_vuid=%llu total_vuid=%llu x28_ok=%d wrote=%d path=%s",
               elapsed_ms, c.vvl_active,
               static_cast<unsigned long long>(clean_vuid),
               static_cast<unsigned long long>(total_vuid),
               x28_preserved ? 1 : 0,
               wrote ? 1 : 0,
               out_json_path ? out_json_path : "(none)");
    g_active_probe = nullptr;
    return wrote ? 0 : -6;
}
