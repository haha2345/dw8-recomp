#ifndef DW8_VK_ADRENO_INTERNAL_H
#define DW8_VK_ADRENO_INTERNAL_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifdef __ANDROID__
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#endif
#include <vulkan/vulkan.h>

#include "vk_adreno_backend.h"
#include "sm3_spv_emit.h"
#include "re-spirv.h"
#include "../d3d9_bridge/d3d9_fmt_table.h"
#include "../sched/dw8_frame_step_gov.h"
#include "../sched/dw8_present_pacer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

/* Compatibility definitions for VK_QCOM_tile_memory_heap if system/NDK headers lack them */
#ifndef VK_QCOM_tile_memory_heap
#define VK_QCOM_tile_memory_heap 1
#define VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME "VK_QCOM_tile_memory_heap"
#define VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM   ((VkMemoryHeapFlagBits)0x00000008u)
#define VK_MEMORY_PROPERTY_TILE_MEMORY_BIT_QCOM ((VkMemoryPropertyFlagBits)0x00000040u)
#define VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM   ((VkImageUsageFlagBits)0x08000000u)
#define VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM  ((VkBufferUsageFlagBits)0x08000000u)
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM   ((VkStructureType)1000547000)
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM ((VkStructureType)1000547001)
#define VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM ((VkStructureType)1000547002)
#define VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM    ((VkStructureType)1000547003)
#define VK_STRUCTURE_TYPE_TILE_MEMORY_SIZE_INFO_QCOM    ((VkStructureType)1000547004)

typedef struct VkPhysicalDeviceTileMemoryHeapFeaturesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        tileMemoryHeap;
} VkPhysicalDeviceTileMemoryHeapFeaturesQCOM;

typedef struct VkPhysicalDeviceTileMemoryHeapPropertiesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        queueSubmitBoundary;
    VkBool32        tileBufferTransfers;
} VkPhysicalDeviceTileMemoryHeapPropertiesQCOM;

typedef struct VkTileMemoryRequirementsQCOM {
    VkStructureType sType;
    void           *pNext;
    VkDeviceSize    size;
    VkDeviceSize    alignment;
} VkTileMemoryRequirementsQCOM;

typedef struct VkTileMemoryBindInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
    VkDeviceMemory  memory;
} VkTileMemoryBindInfoQCOM;

typedef void (VKAPI_PTR *PFN_vkCmdBindTileMemoryQCOM)(
    VkCommandBuffer commandBuffer, const VkTileMemoryBindInfoQCOM *pTileMemoryBindInfo);
#endif /* VK_QCOM_tile_memory_heap */

#ifndef VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM
#define VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM ((VkMemoryHeapFlagBits)0x00000008u)
#endif
#ifndef VK_MEMORY_PROPERTY_TILE_MEMORY_BIT_QCOM
#define VK_MEMORY_PROPERTY_TILE_MEMORY_BIT_QCOM ((VkMemoryPropertyFlagBits)0x00000040u)
#endif
#ifndef VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM
#define VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM ((VkImageUsageFlagBits)0x08000000u)
#endif
#ifndef VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM
#define VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM ((VkBufferUsageFlagBits)0x08000000u)
#endif

#ifndef VK_KHR_dynamic_rendering_local_read
#define VK_KHR_dynamic_rendering_local_read 1
#define VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME "VK_KHR_dynamic_rendering_local_read"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR ((VkStructureType)1000232000)

typedef struct VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR {
    VkStructureType sType;
    void           *pNext;
    VkBool32        dynamicRenderingLocalRead;
} VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR;
#endif

#ifndef VK_EXT_device_fault
#define VK_EXT_device_fault 1
#define VK_EXT_DEVICE_FAULT_EXTENSION_NAME "VK_EXT_device_fault"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT ((VkStructureType)1000341000)
#define VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT            ((VkStructureType)1000341001)
#define VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT              ((VkStructureType)1000341002)

typedef struct VkPhysicalDeviceFaultFeaturesEXT {
    VkStructureType sType;
    void           *pNext;
    VkBool32        deviceFault;
    VkBool32        deviceFaultVendorBinary;
} VkPhysicalDeviceFaultFeaturesEXT;

typedef struct VkDeviceFaultCountsEXT {
    VkStructureType sType;
    void           *pNext;
    uint32_t        addressInfoCount;
    uint32_t        vendorInfoCount;
    VkDeviceSize    vendorBinarySize;
} VkDeviceFaultCountsEXT;

typedef struct VkDeviceFaultAddressInfoEXT {
    int32_t         addressType;
    VkDeviceAddress reportedAddress;
    VkDeviceSize    addressPrecision;
} VkDeviceFaultAddressInfoEXT;

typedef struct VkDeviceFaultVendorInfoEXT {
    char     description[VK_MAX_DESCRIPTION_SIZE];
    uint64_t vendorFaultCode;
    uint64_t vendorFaultData;
} VkDeviceFaultVendorInfoEXT;

typedef struct VkDeviceFaultInfoEXT {
    VkStructureType              sType;
    void                        *pNext;
    char                         description[VK_MAX_DESCRIPTION_SIZE];
    VkDeviceFaultAddressInfoEXT *pAddressInfos;
    VkDeviceFaultVendorInfoEXT  *pVendorInfos;
    void                        *pVendorBinaryData;
} VkDeviceFaultInfoEXT;

typedef VkResult (VKAPI_PTR *PFN_vkGetDeviceFaultInfoEXT)(
    VkDevice device, VkDeviceFaultCountsEXT *pFaultCounts, VkDeviceFaultInfoEXT *pFaultInfo);
#endif /* VK_EXT_device_fault */

#ifndef VK_API_VERSION_1_4
#define VK_API_VERSION_1_4 VK_MAKE_API_VERSION(0, 1, 4, 0)
#endif

#ifndef DW8_CRASH_HANDLER_H
#ifndef DW8_WD_EXEMPT_PSO_PREWARM
#define DW8_WD_EXEMPT_PSO_PREWARM (1u << 3)
#endif
#ifndef DW8_WD_EXEMPT_DRS_RESIZE
#define DW8_WD_EXEMPT_DRS_RESIZE  (1u << 6)
#endif
#endif

namespace dw8::vk {

/* Descriptor layout bindings matching sm3_spv_emit.cpp:
 *   Set 0: b0=VS UBO (4448B), b1=PS UBO (4448B)
 *   Set 1: b0..b15=PS samplers, b16..b19=VS VTF samplers
 *   Set 2: b0..b4=local-read input attachments
 *   Push Constants: 64 bytes (dw8_vk_push_constants_t)
 */
constexpr uint32_t kMaxSamplers = 20u;
constexpr uint32_t kMaxRenderTargets = 4u;
constexpr uint32_t kNullSurfaceId = 0xFFFFFFFFu;
constexpr uint32_t kPrewarmMagicDw8Vk = 0x32563844u; /* "D8V2" (64-byte PsoKey with MRT) */
constexpr uint32_t kPrewarmMagicCache = 0x43415056u;

struct VkDispatch {
    void *lib_handle = nullptr;
    PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance pfn_vkCreateInstance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties pfn_vkEnumerateInstanceExtensionProperties = nullptr;
    PFN_vkEnumerateInstanceLayerProperties pfn_vkEnumerateInstanceLayerProperties = nullptr;

    /* Instance */
    PFN_vkDestroyInstance pfn_vkDestroyInstance = nullptr;
    PFN_vkGetDeviceProcAddr pfn_vkGetDeviceProcAddr = nullptr;
    PFN_vkEnumeratePhysicalDevices pfn_vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties pfn_vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 pfn_vkGetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 pfn_vkGetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties pfn_vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pfn_vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties pfn_vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties pfn_vkGetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkCreateDevice pfn_vkCreateDevice = nullptr;
    PFN_vkDestroySurfaceKHR pfn_vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR pfn_vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR pfn_vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR pfn_vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR pfn_vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
#ifdef __ANDROID__
    PFN_vkCreateAndroidSurfaceKHR pfn_vkCreateAndroidSurfaceKHR = nullptr;
#endif
    PFN_vkCreateDebugUtilsMessengerEXT pfn_vkCreateDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT pfn_vkDestroyDebugUtilsMessengerEXT = nullptr;

    /* Device */
    PFN_vkDestroyDevice pfn_vkDestroyDevice = nullptr;
    PFN_vkDeviceWaitIdle pfn_vkDeviceWaitIdle = nullptr;
    PFN_vkGetDeviceQueue pfn_vkGetDeviceQueue = nullptr;
    PFN_vkQueueSubmit2 pfn_vkQueueSubmit2 = nullptr;
    PFN_vkQueueWaitIdle pfn_vkQueueWaitIdle = nullptr;
    PFN_vkCreateCommandPool pfn_vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool pfn_vkDestroyCommandPool = nullptr;
    PFN_vkResetCommandPool pfn_vkResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers pfn_vkAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers pfn_vkFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer pfn_vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer pfn_vkEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer pfn_vkResetCommandBuffer = nullptr;
    PFN_vkCreateFence pfn_vkCreateFence = nullptr;
    PFN_vkDestroyFence pfn_vkDestroyFence = nullptr;
    PFN_vkWaitForFences pfn_vkWaitForFences = nullptr;
    PFN_vkResetFences pfn_vkResetFences = nullptr;
    PFN_vkCreateSemaphore pfn_vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore pfn_vkDestroySemaphore = nullptr;
    PFN_vkWaitSemaphores pfn_vkWaitSemaphores = nullptr;
    PFN_vkGetSemaphoreCounterValue pfn_vkGetSemaphoreCounterValue = nullptr;
    PFN_vkAllocateMemory pfn_vkAllocateMemory = nullptr;
    PFN_vkFreeMemory pfn_vkFreeMemory = nullptr;
    PFN_vkMapMemory pfn_vkMapMemory = nullptr;
    PFN_vkUnmapMemory pfn_vkUnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges pfn_vkFlushMappedMemoryRanges = nullptr;
    PFN_vkCreateBuffer pfn_vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer pfn_vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements pfn_vkGetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory pfn_vkBindBufferMemory = nullptr;
    PFN_vkCreateImage pfn_vkCreateImage = nullptr;
    PFN_vkDestroyImage pfn_vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements pfn_vkGetImageMemoryRequirements = nullptr;
    PFN_vkGetImageMemoryRequirements2 pfn_vkGetImageMemoryRequirements2 = nullptr;
    PFN_vkBindImageMemory pfn_vkBindImageMemory = nullptr;
    PFN_vkCreateImageView pfn_vkCreateImageView = nullptr;
    PFN_vkDestroyImageView pfn_vkDestroyImageView = nullptr;
    PFN_vkCreateSampler pfn_vkCreateSampler = nullptr;
    PFN_vkDestroySampler pfn_vkDestroySampler = nullptr;
    PFN_vkCreateShaderModule pfn_vkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule pfn_vkDestroyShaderModule = nullptr;
    PFN_vkCreatePipelineCache pfn_vkCreatePipelineCache = nullptr;
    PFN_vkDestroyPipelineCache pfn_vkDestroyPipelineCache = nullptr;
    PFN_vkGetPipelineCacheData pfn_vkGetPipelineCacheData = nullptr;
    PFN_vkMergePipelineCaches pfn_vkMergePipelineCaches = nullptr;
    PFN_vkCreateDescriptorSetLayout pfn_vkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout pfn_vkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout pfn_vkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout pfn_vkDestroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines pfn_vkCreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline pfn_vkDestroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool pfn_vkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool pfn_vkDestroyDescriptorPool = nullptr;
    PFN_vkResetDescriptorPool pfn_vkResetDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets pfn_vkAllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets pfn_vkUpdateDescriptorSets = nullptr;
    PFN_vkCreateSwapchainKHR pfn_vkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR pfn_vkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR pfn_vkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR pfn_vkAcquireNextImageKHR = nullptr;
    PFN_vkQueuePresentKHR pfn_vkQueuePresentKHR = nullptr;
    PFN_vkGetRefreshCycleDurationGOOGLE pfn_vkGetRefreshCycleDurationGOOGLE = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE pfn_vkGetPastPresentationTimingGOOGLE = nullptr;

    /* Command buffer */
    PFN_vkCmdBeginRendering pfn_vkCmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering pfn_vkCmdEndRendering = nullptr;
    PFN_vkCmdPipelineBarrier2 pfn_vkCmdPipelineBarrier2 = nullptr;
    PFN_vkCmdBindPipeline pfn_vkCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets pfn_vkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants pfn_vkCmdPushConstants = nullptr;
    PFN_vkCmdSetViewport pfn_vkCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor pfn_vkCmdSetScissor = nullptr;
    PFN_vkCmdBindVertexBuffers pfn_vkCmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer pfn_vkCmdBindIndexBuffer = nullptr;
    PFN_vkCmdDraw pfn_vkCmdDraw = nullptr;
    PFN_vkCmdDrawIndexed pfn_vkCmdDrawIndexed = nullptr;
    PFN_vkCmdCopyBufferToImage pfn_vkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImage pfn_vkCmdCopyImage = nullptr;
    PFN_vkCmdCopyImageToBuffer pfn_vkCmdCopyImageToBuffer = nullptr;
    PFN_vkCmdCopyBuffer pfn_vkCmdCopyBuffer = nullptr;
    PFN_vkCmdBlitImage pfn_vkCmdBlitImage = nullptr;
    PFN_vkCmdClearAttachments pfn_vkCmdClearAttachments = nullptr;
    PFN_vkCmdSetDepthBias pfn_vkCmdSetDepthBias = nullptr;
    PFN_vkCmdSetStencilReference pfn_vkCmdSetStencilReference = nullptr;
    PFN_vkCmdSetBlendConstants pfn_vkCmdSetBlendConstants = nullptr;
    PFN_vkCmdSetStencilCompareMask pfn_vkCmdSetStencilCompareMask = nullptr;
    PFN_vkCmdSetStencilWriteMask pfn_vkCmdSetStencilWriteMask = nullptr;
    PFN_vkCmdFillBuffer pfn_vkCmdFillBuffer = nullptr;
    PFN_vkCmdBindTileMemoryQCOM pfn_vkCmdBindTileMemoryQCOM = nullptr;
    PFN_vkGetDeviceFaultInfoEXT pfn_vkGetDeviceFaultInfoEXT = nullptr;
};

/* Pass-boundary GPU breadcrumbs (Chapter 9 §9.3.1, pure Vulkan 1.0, ZERO VK_AMD_*) */
constexpr uint32_t kVkBreadcrumbSlots = 4096u; /* 64 KiB = 4096 x 16 B */
constexpr uint32_t kVkCpuDrawRingCap  = 256u;

struct alignas(16) VkBreadcrumbSlot {
    uint32_t frame_stage;             /* (frame & 0xFFFFu)<<16 | (pass_id & 0xFFu)<<8 | stage (0=PRE_BEGIN, 1=POST_END) */
    uint32_t pass_rt_mask;            /* color RT slot mask | (has_depth<<31) | (is_ui_pass<<30) */
    uint32_t last_vs_hash32;          /* low 32 bits of last bound VS hash */
    uint32_t last_ps_hash32_or_draws; /* PRE_BEGIN: 0; POST_END: last_ps_hash32 or (draw_cnt | 0x80000000u) */
};
static_assert(sizeof(VkBreadcrumbSlot) == 16, "VkBreadcrumbSlot must be 16 bytes");

struct VkCpuDrawRingEntry {
    uint32_t draw_idx;
    uint32_t vs_hash32;
    uint32_t ps_hash32;
    uint32_t frame;
};

/* DRS 5-level even-aligned scale table (base 3040x1904) */
constexpr uint32_t kDrsLevelCount = 5u;

/* Lock-free 16 MiB SPSC Command Encoder Ring (DW8_VkEnc) */
enum EncOp : uint16_t {
    ENC_OP_NOP = 0,
    ENC_OP_BEGIN_FRAME = 1,
    ENC_OP_IMG_BARRIER = 2,
    ENC_OP_BLIT_IMAGE = 3,
    ENC_OP_BEGIN_RENDERING = 4,
    ENC_OP_END_RENDERING = 5,
    ENC_OP_CLEAR = 6,
    ENC_OP_DRAW = 7,
    ENC_OP_COPY_IMG_TO_BUF = 8,
    ENC_OP_SUBMIT_PRESENT = 9,
    ENC_OP_FLUSH = 10,
    ENC_OP_SHUTDOWN = 11,
    ENC_OP_COPY_IMAGE = 12,
    ENC_OP_COPY_BUF_TO_IMG = 13,
};

struct EncCopyImagePayload {
    uint32_t frame_idx;
    uint32_t aspect;
    int32_t  src_x;
    int32_t  src_y;
    int32_t  dst_x;
    int32_t  dst_y;
    uint32_t w;
    uint32_t h;
    uint32_t src_layout;
    uint32_t dst_layout;
    uint64_t src_img_u64;
    uint64_t dst_img_u64;
};

struct EncCopyBufToImgPayload {
    uint32_t frame_idx;
    uint32_t buf_off;
    uint32_t w;
    uint32_t h;
    uint32_t dst_layout;
    uint32_t _pad;
    uint64_t buf_u64;
    uint64_t img_u64;
};

struct EncBeginFramePayload {
    uint32_t frame_idx;
};

struct EncImgBarrierPayload {
    uint32_t frame_idx;
    uint32_t src_qf;
    uint32_t dst_qf;
    uint32_t aspect;
    uint32_t old_layout;
    uint32_t new_layout;
    uint32_t base_layer;
    uint32_t layer_count;
    uint64_t image_u64;
    uint64_t src_stage;
    uint64_t src_access;
    uint64_t dst_stage;
    uint64_t dst_access;
};

struct EncBlitImagePayload {
    uint32_t frame_idx;
    int32_t  sx0;
    int32_t  sy0;
    int32_t  sw;
    int32_t  sh;
    int32_t  dx0;
    int32_t  dy0;
    int32_t  dw;
    int32_t  dh;
    uint32_t src_layout;
    uint32_t dst_layout;
    uint32_t filter;
    uint64_t src_img_u64;
    uint64_t dst_img_u64;
};

struct PassEntryClearInfo {
    bool     clear_color = false;
    bool     clear_depth = false;
    bool     clear_stencil = false;
    float    color_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float    depth_val = 1.0f;
    uint32_t stencil_val = 0u;
};

struct EncBeginRenderingPayload {
    uint32_t frame_idx;
    uint32_t rw;
    uint32_t rh;
    uint32_t rt_count;
    int      clear_color;
    int      clear_depth;
    uint8_t  discard_depth_store;
    uint8_t  has_bcr;
    uint8_t  has_stencil;
    uint8_t  clear_stencil;
    uint8_t  _pad_br[4];
    float    clear_rgba[4];
    float    clear_z;
    uint32_t clear_s;
    uint64_t color_view_u64[4];
    uint64_t depth_view_u64;
    uint32_t bcr_slot_idx;
    uint32_t bcr_frame_stage;
    uint32_t bcr_pass_rt_mask;
    uint32_t bcr_vs_hash32;
};

struct EncEndRenderingPayload {
    uint32_t frame_idx;
    uint32_t has_bcr;
    uint32_t bcr_slot_idx;
    uint32_t bcr_frame_stage;
    uint32_t bcr_pass_rt_mask;
    uint32_t bcr_vs_hash32;
    uint32_t bcr_ps_or_draws;
};

constexpr uint32_t kEncMaxClearRects = 16u;
constexpr uint32_t kEncMaxPacketBytes = 2048u;

struct EncClearPayload {
    uint32_t frame_idx;
    uint32_t att_cnt;
    uint32_t rect_cnt;
    uint32_t _pad_clr;
    VkClearAttachment atts[5];
    VkClearRect rects[kEncMaxClearRects];
};
static_assert(sizeof(EncClearPayload) <= kEncMaxPacketBytes, "EncClearPayload must fit in enc worker packet buffer");

struct EncDrawPayload {
    uint32_t frame_idx;
    uint64_t pipe_u64;
    VkViewport vp;
    VkRect2D scissor;
    dw8_vk_push_constants_t pc;
    uint64_t sets_u64[3];
    uint32_t dyn_offs[2];
    uint64_t vb_u64[4];
    uint64_t vb_off[4];
    uint32_t vb_mask;
    uint32_t _vb_pad;
    uint64_t ib_u64;
    uint64_t dummy_vb_u64;
    uint64_t ib_off;
    uint32_t itype;
    uint32_t vcnt;
    uint32_t first_v;
    uint32_t first_i;
    int32_t  base_v;
    uint32_t is_indexed;
    float    depth_bias_const;
    float    depth_bias_slope;
    float    depth_bias_clamp;
    uint32_t stencil_ref;
    float    blend_consts[4];
    uint32_t stencil_compare_mask;
    uint32_t stencil_write_mask;
};
static_assert(sizeof(EncDrawPayload) <= kEncMaxPacketBytes, "EncDrawPayload must fit in enc worker packet buffer");

struct EncCopyImgToBufPayload {
    uint32_t frame_idx;
    uint32_t w;
    uint32_t h;
    uint32_t img_layout;
    uint64_t img_u64;
    uint64_t buf_u64;
};

struct EncSubmitPresentPayload {
    uint32_t frame_idx;
    uint32_t has_swap;
    uint64_t seq;
    uint64_t img_avail_u64;
    uint64_t render_done_u64;
    uint64_t in_flight_u64;
    uint64_t dma_sem_u64;
    uint64_t dma_wait_val;
    int32_t  submit_ok;
};

struct EncFlushPayload {
    uint64_t seq;
};

struct alignas(64) SpscEncRing {
    uint8_t *buf = nullptr;
    uint32_t capacity = DW8_VK_ENC_RING_BYTES;
    alignas(64) std::atomic<uint32_t> write_pos{0};
    alignas(64) std::atomic<uint32_t> read_pos{0};

    bool init(uint32_t cap = DW8_VK_ENC_RING_BYTES);
    void shutdown();
    bool push_packet(uint16_t op, const void *payload, uint16_t payload_bytes);
    bool pop_packet(uint16_t &out_op, void *out_payload, uint16_t &out_bytes, uint16_t max_bytes);
};

struct PsoKey {
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
    uint32_t vdecl_hash = 0;
    uint32_t prim_topology = 3; /* VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST */
    uint32_t color_format = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t color_formats_mrt[3] = {0, 0, 0};
    uint32_t rt_count = 1;
    uint32_t depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    uint32_t cull_mode = VK_CULL_MODE_NONE;
    uint32_t blend_key = 0;
    uint32_t depth_stencil_key = 0;
    uint32_t _pad = 0;

    bool operator==(const PsoKey &o) const {
        return vs_hash == o.vs_hash && ps_hash == o.ps_hash && vdecl_hash == o.vdecl_hash &&
               prim_topology == o.prim_topology && color_format == o.color_format &&
               color_formats_mrt[0] == o.color_formats_mrt[0] &&
               color_formats_mrt[1] == o.color_formats_mrt[1] &&
               color_formats_mrt[2] == o.color_formats_mrt[2] &&
               rt_count == o.rt_count &&
               depth_format == o.depth_format && cull_mode == o.cull_mode &&
               blend_key == o.blend_key && depth_stencil_key == o.depth_stencil_key &&
               _pad == o._pad;
    }
};
static_assert(sizeof(PsoKey) == 64, "PsoKey must have zero implicit padding");

struct PsoKeyHash {
    size_t operator()(const PsoKey &k) const {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&k);
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < sizeof(PsoKey); ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return static_cast<size_t>(h);
    }
};

struct VertexAttrDesc {
    uint32_t location;
    uint32_t stream;
    uint32_t offset;
    VkFormat format;
    uint32_t stride;
};

struct RawVertexElem {
    uint16_t stream;
    uint16_t offset;
    uint8_t  type;
    uint8_t  method;
    uint8_t  usage;
    uint8_t  usage_idx;
};

struct VertexDeclObj {
    uint32_t id = 0;
    uint32_t hash32 = 0;
    std::vector<VertexAttrDesc> attrs;
    std::vector<RawVertexElem> raw_elems;
};

struct BufferObj {
    uint32_t id = 0;
    uint32_t size = 0;
    uint32_t usage = 0;
    int      is_index = 0;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void    *mapped = nullptr;
    /* Dynamic per-frame versioning to prevent overwriting in-flight draws */
    VkBuffer live_buf = VK_NULL_HANDLE;
    uint32_t live_base_off = 0;
    uint8_t *live_ptr = nullptr;
    uint64_t live_frame_id = UINT64_MAX;
    uint64_t last_drawn_frame = UINT64_MAX;
    bool     persistent_dirty = false;
    std::vector<uint8_t> shadow; /* enables fast recreate on DEVICE_LOST */
};

struct ShadowMipSlice {
    uint32_t level = 0;
    uint32_t layer = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t d = 1;
    std::vector<uint8_t> bytes;
};

struct TextureObj {
    uint32_t id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t guest_w = 0;
    uint32_t guest_h = 0;
    uint32_t orig_w = 0;
    uint32_t orig_h = 0;
    uint32_t depth = 1;
    uint32_t array_layers = 1;
    uint32_t levels = 1;
    uint32_t active_view_levels = 1u;
    uint32_t uploaded_mip_mask = 0;
    uint32_t face_uploaded_mip_mask[6] = {};
    uint32_t d3d_fmt = 0;
    VkFormat vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkImage  image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView view_srgb = VK_NULL_HANDLE;
    VkImageView sample_view = VK_NULL_HANDLE; /* depth-only view when is_depth != 0 */
    VkImage  depth_copy_img = VK_NULL_HANDLE; /* lazy read-only snapshot for simultaneous INTZ read+test */
    VkDeviceMemory depth_copy_mem = VK_NULL_HANDLE;
    VkImageView depth_copy_view = VK_NULL_HANDLE;
    VkImageLayout depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t depth_copy_w = 0;
    uint32_t depth_copy_h = 0;
    uint8_t  depth_copy_dirty = 1;
    uint8_t  _pad_dcopy[3] = {};
    VkImage  color_copy_img = VK_NULL_HANDLE; /* lazy DRS-scaled snapshot for active color RT sampling */
    VkDeviceMemory color_copy_mem = VK_NULL_HANDLE;
    VkImageView color_copy_view = VK_NULL_HANDLE;
    VkImageView color_copy_view_srgb = VK_NULL_HANDLE;
    VkImageLayout color_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t color_copy_w = 0;
    uint32_t color_copy_h = 0;
    int32_t  color_dirty_x0 = 0;
    int32_t  color_dirty_y0 = 0;
    int32_t  color_dirty_x1 = 0;
    int32_t  color_dirty_y1 = 0;
    uint8_t  color_copy_dirty = 1;
    uint8_t  _pad_ccopy[3] = {};
    /* Double-buffered HOST_VISIBLE|HOST_COHERENT readback slots for D3D9 GetRenderTargetData
     * (e.g. 1x1 R32F HDR luminance auto-exposure & SH lightprobes) */
    VkBuffer rb_buf[DW8_VK_MAX_FRAMES_IN_FLIGHT] = {};
    VkDeviceMemory rb_mem[DW8_VK_MAX_FRAMES_IN_FLIGHT] = {};
    void    *rb_ptr[DW8_VK_MAX_FRAMES_IN_FLIGHT] = {};
    uint32_t rb_cap = 0;
    uint8_t  rb_auto_stage = 0;
    uint8_t  rb_dirty_in_open_cmd = 0;
    uint8_t  rb_slot_valid[DW8_VK_MAX_FRAMES_IN_FLIGHT] = {};
    int8_t   rb_latest_submitted_slot = -1;
    int8_t   rb_latest_completed_slot = -1;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    int      is_rt = 0;
    int      is_depth = 0;
    int      is_cube = 0;
    int      is_3d = 0;
    int      uses_tile_heap = 0;
    uint8_t  is_promoted_rt = 0;
    uint8_t  is_promoted_shadow = 0;
    uint8_t  is_depth_sampled = 0;
    uint8_t  is_native_bc = 0;
    uint32_t selected_mem_type = 0;
    /* CPU shadow for DEVICE_LOST recreation */
    uint32_t shadow_w = 0;
    uint32_t shadow_h = 0;
    uint32_t shadow_d = 1;
    uint32_t shadow_bpp = 4;
    std::vector<std::vector<uint8_t>> shadow_layers;
    std::vector<ShadowMipSlice> shadow_extra_mips;
};

struct VsInDecl {
    uint8_t declared = 0;
    uint8_t usage = 0;
    uint8_t uindex = 0;
};

struct ShaderObj {
    uint32_t id = 0;
    int      is_ps = 0;
    int      has_texkill = 0;
    uint64_t hash64 = 0;
    uint32_t ubo_vec4_count = 0;
    uint32_t sampler_mask = 0;
    uint32_t input_mask = 0;
    uint32_t output_mask = 0;
    uint32_t vs_out_loc_mask = 0;
    uint32_t ps_in_loc_mask = 0;
    VsInDecl vs_in_decls[16]{};
    VkShaderModule module = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, VkShaderModule> trimmed_ps_modules;
    std::unordered_map<uint64_t, VkShaderModule> spec_ps_modules;
    std::unordered_map<uint32_t, std::shared_ptr<respv::Shader>> trimmed_base_respv;
    std::shared_ptr<respv::Shader> parsed_respv;
    std::vector<uint32_t> base_spv_words;
    std::vector<uint32_t> spv_words;
    std::vector<uint32_t> bytecode;
};

struct SpvCacheKey {
    uint64_t bytecode_hash64 = 0;
    uint32_t options_hash32 = 0;
    bool operator==(const SpvCacheKey &o) const {
        return bytecode_hash64 == o.bytecode_hash64 && options_hash32 == o.options_hash32;
    }
    bool operator<(const SpvCacheKey &o) const {
        if (bytecode_hash64 != o.bytecode_hash64) return bytecode_hash64 < o.bytecode_hash64;
        return options_hash32 < o.options_hash32;
    }
};

struct SpvCacheKeyHash {
    size_t operator()(const SpvCacheKey &k) const {
        uint64_t h = k.bytecode_hash64;
        h ^= static_cast<uint64_t>(k.options_hash32) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};

struct CachedSpvEntry {
    uint64_t bytecode_hash64 = 0;
    uint32_t options_hash32 = 0;
    uint32_t is_ps = 0;
    uint32_t input_mask = 0;
    uint32_t output_mask = 0;
    uint32_t sampler_mask = 0;
    uint32_t cube_sampler_mask = 0;
    uint32_t vol_sampler_mask = 0;
    uint32_t ubo_vec4_count = 0;
    uint32_t vs_out_loc_mask = 0;
    uint32_t ps_in_loc_mask = 0;
    uint32_t flags = 0;
    std::vector<uint32_t> spv;
    VkShaderModule module = VK_NULL_HANDLE;
};

struct OverflowDynBuf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t *ptr = nullptr;
    uint32_t cap = 0;
    uint32_t cursor = 0;
};

struct FrameSync {
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> retired_cmds;
    VkFence in_flight = VK_NULL_HANDLE;
    VkSemaphore img_avail = VK_NULL_HANDLE;
    VkSemaphore render_done = VK_NULL_HANDLE;
    VkBuffer dyn_ubo_buf = VK_NULL_HANDLE;
    VkDeviceMemory dyn_ubo_mem = VK_NULL_HANDLE;
    uint8_t *dyn_ubo_ptr = nullptr;
    uint32_t dyn_ubo_cursor = 0;
    uint32_t dyn_ubo_cap = 4u * 1024u * 1024u;
    std::vector<OverflowDynBuf> overflow_ubos;
    uint64_t ubo_frame_id = UINT64_MAX;
    VkBuffer cur_vs_ubo_buf = VK_NULL_HANDLE;
    uint32_t cur_vs_ubo_off = 0;
    VkBuffer cur_ps_ubo_buf = VK_NULL_HANDLE;
    uint32_t cur_ps_ubo_off = 0;
    VkBuffer dyn_geom_buf = VK_NULL_HANDLE;
    VkDeviceMemory dyn_geom_mem = VK_NULL_HANDLE;
    uint8_t *dyn_geom_ptr = nullptr;
    uint32_t dyn_geom_cursor = 0;
    uint32_t dyn_geom_cap = 8u * 1024u * 1024u;
    std::vector<OverflowDynBuf> overflow_geoms;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> overflow_desc_pools;
    VkDescriptorSet cached_set0 = VK_NULL_HANDLE;
    VkBuffer cached_set0_ub0 = VK_NULL_HANDLE;
    VkBuffer cached_set0_ub1 = VK_NULL_HANDLE;
    VkDescriptorSet cached_set1 = VK_NULL_HANDLE;
    VkDescriptorImageInfo cached_set1_imgs[kMaxSamplers]{};
    VkDescriptorSet cached_set2 = VK_NULL_HANDLE;
    VkDescriptorImageInfo cached_set2_lrs[5]{};
    std::vector<VkImageView> deferred_views;
    std::vector<VkImage> deferred_images;
    std::vector<VkBuffer> deferred_buffers;
    std::vector<VkDeviceMemory> deferred_mems;
    std::vector<VkShaderModule> deferred_shaders;
};

struct AdrenoBackend {
    std::recursive_mutex mtx;
    int initialized = 0;
    int active = 0;
    int headless_offscreen = 0;
    int validation_layer_active = 0;

    VkDispatch vk{};
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties phys_props{};
    VkPhysicalDeviceMemoryProperties mem_props{};

    uint32_t gfx_qf = 0;
    uint32_t xfer_qf = 0;
    int has_dedicated_xfer_qf = 0;
    VkQueue gfx_queue = VK_NULL_HANDLE;
    VkQueue xfer_queue = VK_NULL_HANDLE;

    /* Dedicated QF[1] Async DMA staging ring + Timeline Semaphore */
    VkCommandPool xfer_cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer xfer_cmd = VK_NULL_HANDLE;
    VkBuffer dma_ring_buf = VK_NULL_HANDLE;
    VkDeviceMemory dma_ring_mem = VK_NULL_HANDLE;
    uint8_t *dma_ring_ptr = nullptr;
    uint32_t dma_ring_cursor = 0;
    VkSemaphore dma_timeline_sem = VK_NULL_HANDLE;
    uint64_t dma_timeline_val = 0;

    /* Optional Adreno 840 Heap[2] tile memory + FDM */
    int has_tile_memory_qcom = 0;
    int has_local_read = 0;
    int has_fdm = 0;
    int fdm_requested = 0;
    int bench_cpu_only = 0;
    int has_display_timing = 0;
    int has_maintenance5 = 0;
    int has_device_fault = 0;
    int has_texture_compression_bc = 0;
    int mem_type_tile_qcom = -1; /* Type[10] */
    int mem_type_lazy = -1;      /* Type[9] */
    int mem_type_dev_local = -1; /* Type[0] */
    int mem_type_wc = -1;        /* Type[4] */
    VkDeviceMemory tile_heap_mem = VK_NULL_HANDLE;

    /* Swapchain & render targets */
    void *native_window = nullptr;
    uint64_t surface_gen = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkSemaphore> swap_render_done;
    VkFormat swap_format = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t out_width = DW8_VK_NATIVE_WIDTH;
    uint32_t out_height = DW8_VK_NATIVE_HEIGHT;
    uint32_t scene_width = DW8_VK_NATIVE_WIDTH;
    uint32_t scene_height = DW8_VK_NATIVE_HEIGHT;
    uint32_t guest_bb_w = 1920u;
    uint32_t guest_bb_h = 1200u;
    uint32_t backbuf_d3d_fmt = 21; /* D3DFMT_A8R8G8B8 */
    uint32_t depth_d3d_fmt = 75;   /* D3DFMT_D24S8 */
    VkFormat depth_vk_fmt = VK_FORMAT_D24_UNORM_S8_UINT;

    /* Offscreen 3D scene RT + Depth + optional 32x32 FDM map + UI/Composite RT + Gamma LUT/Out + 1x1 white dummy */
    TextureObj scene_rt{};
    TextureObj scene_depth{};
    TextureObj composite_rt{};
    TextureObj gamma_out_rt{};
    TextureObj gamma_lut_tex{};
    VkSampler gamma_lut_sampler = VK_NULL_HANDLE;
    uint16_t gamma_ramp[3][256]{};
    int gamma_is_identity = 1;
    int gamma_lut_dirty = 1;
    std::vector<uint32_t> gamma_lut_spv_words;
    TextureObj fdm_map{};
    TextureObj dummy_white_tex{};
    int scene_touched_this_frame = 0;
    int composite_touched_this_frame = 0;

    /* Descriptors & layouts: Set 0 (UBOs b0/b1), Set 1 (Samplers b0..15), Set 2 (LocalRead b0..4) */
    VkDescriptorSetLayout set0_ubo_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout set1_samp_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout set2_local_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    VkSampler default_sampler = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, VkSampler> sampler_cache;
    VkBuffer dummy_attr_buf = VK_NULL_HANDLE;
    VkDeviceMemory dummy_attr_mem = VK_NULL_HANDLE;

    /* Frame sync & command encoding */
    FrameSync frames[DW8_VK_MAX_FRAMES_IN_FLIGHT]{};
    uint32_t cur_frame = 0;
    int recording_frame = 0;
    int rendering_active = 0;
    int cur_render_srgb = 0;
    uint32_t active_pass_rt[4] = {};
    uint32_t active_pass_ds = 0;
    uint32_t active_pass_rt_count = 0;
    uint32_t active_pass_rw = 0;
    uint32_t active_pass_rh = 0;
    uint64_t active_pass_color_view0 = 0;
    uint64_t active_pass_depth_view = 0;
    uint32_t cur_swap_idx = 0;
    SpscEncRing enc_ring{};
    pthread_t enc_thread{};
    int enc_thread_started = 0;
    std::atomic<int> enc_running{0};
    std::atomic<uint64_t> enc_pushed_seq{0};
    std::atomic<uint64_t> enc_done_seq{0};
    std::atomic<int> enc_last_submit_rc{0};
    std::mutex enc_wake_mtx;
    std::condition_variable enc_wake_cv;
    std::condition_variable enc_done_cv;
    uint64_t pending_dma_wait_val = 0;

    /* Resource tables */
    std::unordered_map<uint32_t, BufferObj> buffers;
    std::unordered_map<uint32_t, TextureObj> textures;
    std::unordered_map<uint32_t, ShaderObj> shaders;
    std::unordered_map<uint32_t, VertexDeclObj> vdecls;
    std::unordered_map<SpvCacheKey, CachedSpvEntry, SpvCacheKeyHash> prewarm_spv;
    uint64_t spv_strict_rejections = 0;
    uint64_t spv_jit_fallbacks = 0;
    std::unordered_map<PsoKey, VkPipeline, PsoKeyHash> pso_cache;
    std::vector<PsoKey> prewarm_pso_keys;
    std::unordered_map<PsoKey, std::vector<VertexAttrDesc>, PsoKeyHash> prewarm_pso_attrs;
    std::unordered_map<PsoKey, std::vector<VertexAttrDesc>, PsoKeyHash> pso_attrs;

    /* M2.4 (WP-B3): 6D .cache.meta self-heal, out-of-lock parallel prewarm & user_learned.dw8vk */
    std::vector<uint8_t> loaded_pipeline_cache_blob;
    bool pso_cache_loaded_valid = false;
    bool pso_cache_self_heal_pending = false;
    int  in_pso_prewarm = 0;
    uint64_t pso_cache_uuid_mismatches = 0;
    uint64_t pso_cache_self_heals = 0;
    uint64_t pso_prewarm_last_threads = 0;
    uint64_t pso_prewarm_last_compiled = 0;
    uint64_t pso_prewarm_merge_calls = 0;
    double   pso_prewarm_last_ms = 0.0;
    bool     pso_prewarm_last_wd_exempt = false;
    bool     pso_prewarm_last_out_of_lock = false;
    uint64_t user_learned_loaded_records = 0;
    uint64_t user_learned_appended_records = 0;
    uint64_t user_learned_compactions = 0;
    uint64_t user_learned_bad_tail_truncations = 0;
    uint64_t user_learned_bad_tail_bytes = 0;
    std::unordered_map<PsoKey, std::vector<VertexAttrDesc>, PsoKeyHash> learned_pso_attrs;

    /* Built-in shaders */
    VkShaderModule builtin_vs_quad = VK_NULL_HANDLE;
    VkShaderModule builtin_vs_rhw = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_copy = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_ffp = VK_NULL_HANDLE;
    std::shared_ptr<respv::Shader> builtin_ps_ffp_respv;
    std::unordered_map<uint32_t, VkShaderModule> builtin_ps_ffp_spec_modules;
    VkShaderModule builtin_ps_vcol = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_white = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_hexdof = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_sgsr2_conv = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_sgsr2_up = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_cas = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_spatial_cr_cas = VK_NULL_HANDLE;
    VkShaderModule builtin_ps_gamma_lut = VK_NULL_HANDLE;

    /* DRS 0..4 state & cooldown hysteresis */
    int drs_level = 0;
    int drs_explicit_env = 0;
    int drs_explicit_zero = 0;
    int drs_sweep_active = 0;
    uint32_t drs_last_switch_frame = 0;
    uint32_t drs_cooldown_frames = 120u;

    /* Pass-boundary GPU breadcrumbs (64 KiB = 4096 x 16 B, HOST_VISIBLE|HOST_COHERENT TRANSFER_DST) */
    int breadcrumb_mode = 1; /* DW8_VK_BREADCRUMBS=0/1/2 */
    VkBuffer breadcrumb_buf = VK_NULL_HANDLE;
    VkDeviceMemory breadcrumb_mem = VK_NULL_HANDLE;
    VkBreadcrumbSlot *breadcrumb_ptr = nullptr;
    std::atomic<uint32_t> breadcrumb_cursor{0};
    VkCpuDrawRingEntry cpu_draw_ring[kVkCpuDrawRingCap]{};
    std::atomic<uint32_t> cpu_draw_ring_head{0};
    std::atomic<uint32_t> cpu_draw_seq{0};
    uint32_t pass_id_counter = 0;
    uint32_t active_pass_draw_count = 0;
    uint32_t active_pass_bcr_rt_mask = 0;
    uint32_t active_pass_last_vs_h32 = 0;
    uint32_t active_pass_last_ps_h32 = 0;
    uint64_t last_hitch_pso_misses = 0;
    uint64_t frame_draw_count = 0;
    uint64_t sync_spec_variants_compiled = 0;
    uint64_t sync_spec_total_us = 0;
    uint64_t sync_spec_max_us = 0;
    uint64_t sync_pso_total_us = 0;
    uint64_t sync_pso_max_us = 0;
    uint64_t lrz_load_op_clear_promotions = 0;
    uint64_t lrz_identity_blend_elisions = 0;
    uint64_t lrz_depthwrite_blend_hazards = 0;

    /* Current bound D3D9 pipeline state */
    uint32_t bound_vs = 0;
    uint32_t bound_ps = 0;
    uint32_t bound_vdecl = 0;
    uint32_t bound_fvf = 0;
    uint32_t bound_ib = 0;
    uint32_t bound_vb[16] = {};
    uint32_t bound_vb_off[16] = {};
    uint32_t bound_vb_stride[16] = {};
    uint32_t bound_tex[kMaxSamplers] = {};
    uint32_t bound_dmap_tex = 0;
    uint32_t dmap_sampler_states[16] = {};
    uint32_t bound_rt[4] = {};
    uint32_t bound_ds = 0;
    uint32_t render_states[256] = {};
    uint32_t tss_states[8][36] = {};
    uint32_t sampler_states[kMaxSamplers][16] = {};
    float    clip_planes[6][4] = {};
    int      clip_planes_dirty = 1;
    uint32_t cur_vp_x = 0, cur_vp_y = 0, cur_vp_w = 1920u, cur_vp_h = 1200u;
    float cur_vp_minz = 0.0f, cur_vp_maxz = 1.0f;
    int scissor_enable = 0;
    VkRect2D cur_scissor{{0, 0}, {1920u, 1200u}};
    dw8_vk_push_constants_t push_consts{};
    uint64_t last_present_ns = 0;

    /* Frame dump requests */
    struct DumpReq {
        uint32_t frame_num = 0;
        std::string path;
    };
    std::vector<DumpReq> dump_frames;
    uint32_t monotonic_frame_counter = 0;

    /* Telemetry & thermal */
    int thermal_level = 0;
    dw8_present_pacer_t pacer{};
    bool pacer_inited = false;
    dw8_frame_step_gov_t frame_step_gov{};
    bool frame_step_gov_inited = false;
    std::atomic<uint64_t> vuid_errors{0};
    dw8_vk_telemetry_t telemetry{};
    std::string prewarm_dir = "build/android_arm64/prewarm";
};

AdrenoBackend &backend();

/* Core helpers exposed to vk_adreno_ops.cpp */
uint32_t find_memory_type_exact(uint32_t type_bits, VkMemoryPropertyFlags req_flags, int prefer_idx = -1);
uint32_t allocate_image_with_tile_fallback(TextureObj &tex, VkImageCreateFlags flags,
                                           VkImageUsageFlags usage, uint32_t w, uint32_t h,
                                           VkFormat fmt, VkImageAspectFlags aspect,
                                           uint32_t depth = 1u, uint32_t array_layers = 1u,
                                           VkImageType img_type = VK_IMAGE_TYPE_2D,
                                           VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D);
void enc_push_and_wake(AdrenoBackend &b, uint16_t op, const void *payload, uint16_t bytes);
void flush_enc_worker(AdrenoBackend &b);
void start_enc_worker(AdrenoBackend &b);
void stop_enc_worker(AdrenoBackend &b);
VkCommandBuffer ensure_frame_cmd_begun(AdrenoBackend &b);
void ensure_rendering_started(AdrenoBackend &b, const PassEntryClearInfo *entry_clear = nullptr);
void end_rendering_if_active(AdrenoBackend &b);
VkDescriptorPool create_frame_desc_pool(AdrenoBackend &b);
void transition_image_barrier(AdrenoBackend &b, VkCommandBuffer cmd, VkImage img,
                              VkImageAspectFlags aspect, VkImageLayout old_layout,
                              VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
                              VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                              VkAccessFlags2 dst_access);
VkFormat d3d_to_vk_format(uint32_t d3d_fmt, int *out_is_depth = nullptr);
VkFormat d3d_to_vk_format_dim(uint32_t d3d_fmt, int *out_is_depth, bool is_3d);
bool is_bc_vk_format(VkFormat fmt);
VkFormat srgb_counterpart_format(VkFormat fmt);
bool native_bc_enabled(const AdrenoBackend &b);
uint64_t vk_fmt_level_bytes(VkFormat fmt, uint32_t w, uint32_t h, uint32_t d = 1u,
                            uint32_t *out_row_bytes = nullptr,
                            uint32_t *out_rows_per_slice = nullptr);
VkPipeline compile_graphics_pipeline_lockfree(const VkDispatch &vk,
                                              VkDevice device,
                                              VkPipelineLayout pipeline_layout,
                                              VkPipelineCache target_cache,
                                              const PsoKey &key,
                                              VkShaderModule vs_mod,
                                              VkShaderModule ps_mod,
                                              const std::vector<VertexAttrDesc> &attrs);
VkPipeline get_or_build_pso(AdrenoBackend &b, uint32_t prim_type, int use_builtin_hexdof = 0);
uint32_t alloc_frame_ubo_slice(AdrenoBackend &b, const void *data, uint32_t bytes, VkBuffer *out_buf = nullptr);
void prewarm_builtin_only_locked(AdrenoBackend &b);
void prewarm_builtin_psos(AdrenoBackend &b);
void destroy_texture_obj(AdrenoBackend &b, TextureObj &t);
void refresh_texture_view_mip_clamp(AdrenoBackend &b, TextureObj &tex);
void flush_deferred_destroys(AdrenoBackend &b, FrameSync &fs);
void init_default_d3d9_states(AdrenoBackend &b);
bool is_depth_texture_format(uint32_t d3d_fmt);
bool is_transient_depth_ds(const AdrenoBackend &b, const TextureObj *ds);
void compute_promoted_rt_dims(const AdrenoBackend &b, uint32_t orig_w, uint32_t orig_h,
                              int is_rt, int is_depth, uint32_t &out_w, uint32_t &out_h,
                              bool &out_is_promoted_rt, bool &out_is_promoted_shadow);
void recreate_promoted_offscreen_textures(AdrenoBackend &b);
void compute_drs_dims(int level, uint32_t out_w, uint32_t out_h, uint32_t &out_sw, uint32_t &out_sh);
void invalidate_all_cached_descriptors(AdrenoBackend &b);
void emit_breadcrumb_fill(AdrenoBackend &b, VkCommandBuffer cmd, uint32_t slot_idx,
                          uint32_t frame_stage, uint32_t pass_rt_mask,
                          uint32_t vs_hash32, uint32_t ps_or_draws);
void dump_device_fault_and_breadcrumbs(AdrenoBackend &b, const char *reason);
void reset_depth_copy_meta(TextureObj &t);
void reset_gamma_ramp_identity(AdrenoBackend &b);
inline bool vk_format_has_stencil(VkFormat fmt) {
    return fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
           fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           fmt == VK_FORMAT_D16_UNORM_S8_UINT ||
           fmt == VK_FORMAT_S8_UINT;
}
inline VkImageAspectFlags vk_depth_aspect_for_format(VkFormat fmt) {
    return vk_format_has_stencil(fmt)
               ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
               : VK_IMAGE_ASPECT_DEPTH_BIT;
}
void apply_drs_resize_now(AdrenoBackend &b, int target_level, int want_drs, bool force_recreate_rt);
bool spv_strict_options_enabled();
dw8_vk_spv_options_t make_runtime_spv_options(uint32_t *out_opt_hash32 = nullptr);
bool specialize_respv_ps_words(const respv::Shader &parsed,
                               uint32_t alpha_func,
                               uint32_t ps_srgb_write,
                               std::vector<uint32_t> &out_words);
CachedSpvEntry *find_prewarm_spv_entry(AdrenoBackend &b, uint64_t bytecode_hash64,
                                       uint32_t expected_opt_hash32, bool strict_opts);

/* Always non-null engine observer callback table (defaults to standalone D3D9 constant bank) */
inline const dw8_rhi_engine_callbacks_t &rhi_cbs() {
    return *dw8_vk_get_engine_callbacks();
}

} /* namespace dw8::vk */

#endif /* DW8_VK_ADRENO_INTERNAL_H */
