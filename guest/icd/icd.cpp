#define VK_USE_PLATFORM_WAYLAND_KHR 1
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <wayland-client.h>
#include "linux-dmabuf-unstable-v1-client-protocol.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "protocol.h"
#include "vk_protocol.h"
#include "vk_stream.hpp"
#include "vk_transport.hpp"

using vgpu::ByteReader;
using vgpu::ByteWriter;
using vgpu_icd::HostGpuBo;
using vgpu_icd::ShmBo;
using vgpu_icd::VgpuClientChannel;

namespace {

std::atomic<uint64_t> g_next_id{1};
inline uint64_t alloc_id() { return g_next_id.fetch_add(1); }

static uint32_t vk_format_to_drm_fourcc(VkFormat fmt, bool opaque) {
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return opaque ? VGPU_FORMAT_XRGB8888 : VGPU_FORMAT_ARGB8888;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return opaque ? VGPU_FORMAT_XBGR8888 : VGPU_FORMAT_ABGR8888;
        default:
            return opaque ? VGPU_FORMAT_XRGB8888 : VGPU_FORMAT_ARGB8888;
    }
}

/* ============================================================================
 * ICD Handle Structures (Dispatchable handles start with VK_LOADER_DATA)
 * ============================================================================ */

struct VgpuInstance;
struct VgpuDevice;

struct VgpuPhysicalDevice {
    VK_LOADER_DATA loader_data;
    VgpuInstance* instance = nullptr;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceFeatures feats{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    std::vector<VkQueueFamilyProperties> queue_families;
    uint32_t host_ptr_mem_type_bits = 0;
    bool has_ext_host_memory = false;
};

struct VgpuInstance {
    VK_LOADER_DATA loader_data;
    VgpuClientChannel channel;
    VgpuPhysicalDevice phys_dev{};
    bool phys_loaded = false;
};

struct VgpuQueue {
    VK_LOADER_DATA loader_data;
    VgpuDevice* device = nullptr;
    uint32_t family_index = 0;
    uint32_t queue_index = 0;
};

struct VgpuMemory {
    uint64_t id = 0;
    VgpuDevice* device = nullptr;
    uint64_t size = 0;
    uint32_t mem_type = 0;
    bool is_shm = false;
    ShmBo shm_bo{};
};

struct VgpuBuffer {
    uint64_t id = 0;
    VkMemoryRequirements mem_req{};
};

struct VgpuImage {
    uint64_t id = 0;
    uint64_t host_resource_id = 0;
    VkMemoryRequirements mem_req{};
    bool owned_by_swapchain = false;
};

struct VgpuHandle {
    uint64_t id = 0;
};

struct VgpuCommandPool {
    uint64_t id = 0;
    uint32_t queue_family = 0;
};

struct VgpuCommandBuffer {
    VK_LOADER_DATA loader_data;
    VgpuDevice* device = nullptr;
    uint64_t id = 0;
    VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    VkCommandBufferUsageFlags usage_flags = 0;
    ByteWriter stream;
    bool recorded = false;
};

struct VgpuDevice {
    VK_LOADER_DATA loader_data;
    VgpuInstance* instance = nullptr;
    VgpuPhysicalDevice* phys = nullptr;
    uint64_t id = 0;
    uint32_t host_ptr_mem_type_bits = 0;
    VgpuQueue queue{};
};

/* Wayland WSI Surface & Swapchain */
struct VgpuWaylandSurface {
    wl_display* display = nullptr;
    wl_surface* surface = nullptr;
    wl_event_queue* queue = nullptr;
    wl_display* wrapped_display = nullptr;
    wl_registry* registry = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
};

struct VgpuSwapchainSlot {
    VgpuImage* image = nullptr;
    HostGpuBo bo{};
    wl_buffer* wl_buf = nullptr;
    bool busy = false;
};

struct VgpuSwapchain {
    VgpuDevice* device = nullptr;
    VgpuWaylandSurface* surface = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VgpuSwapchainSlot> slots;
    uint32_t next_idx = 0;
    wl_callback* frame_cb = nullptr;
    bool frame_pending = false;
};

/* Helper casts */
template <typename T, typename H>
inline T* from_handle(H h) { return reinterpret_cast<T*>(h); }

template <typename H, typename T>
inline H to_handle(T* p) { return reinterpret_cast<H>(p); }

template <typename H>
inline uint64_t handle_id(H h) {
    return h ? reinterpret_cast<VgpuHandle*>(h)->id : 0ULL;
}

inline uint64_t buf_id(VkBuffer b) { return b ? from_handle<VgpuBuffer>(b)->id : 0ULL; }
inline uint64_t img_id(VkImage i)  { return i ? from_handle<VgpuImage>(i)->id : 0ULL; }
inline uint64_t mem_id(VkDeviceMemory m) { return m ? from_handle<VgpuMemory>(m)->id : 0ULL; }

/* ============================================================================
 * Wayland WSI Listeners
 * ============================================================================ */

static void on_dmabuf_registry_global(void* data, wl_registry* reg, uint32_t name,
                                      const char* iface, uint32_t ver) {
    auto* surf = static_cast<VgpuWaylandSurface*>(data);
    if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        surf->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 3u)));
    }
}
static void on_dmabuf_registry_remove(void*, wl_registry*, uint32_t) {}

static const wl_registry_listener kWsiRegistryListener = {
    .global = on_dmabuf_registry_global,
    .global_remove = on_dmabuf_registry_remove,
};

static void on_wsi_buffer_release(void* data, wl_buffer*) {
    auto* slot = static_cast<VgpuSwapchainSlot*>(data);
    slot->busy = false;
}

static const wl_buffer_listener kWsiBufferListener = {
    .release = on_wsi_buffer_release,
};

static void on_wsi_frame_done(void* data, wl_callback* cb, uint32_t) {
    auto* sc = static_cast<VgpuSwapchain*>(data);
    wl_callback_destroy(cb);
    if (sc->frame_cb == cb) sc->frame_cb = nullptr;
    sc->frame_pending = false;
}

static const wl_callback_listener kWsiFrameListener = {
    .done = on_wsi_frame_done,
};

/* ============================================================================
 * Supported Extensions Tables
 * ============================================================================ */

static const VkExtensionProperties kInstanceExtensions[] = {
    { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION },
    { VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_SPEC_VERSION },
    { VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_SPEC_VERSION },
    { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_SPEC_VERSION },
    { VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_SPEC_VERSION },
};

static const VkExtensionProperties kDeviceExtensions[] = {
    { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION },
    { VK_KHR_MAINTENANCE1_EXTENSION_NAME, VK_KHR_MAINTENANCE1_SPEC_VERSION },
    { VK_KHR_MAINTENANCE2_EXTENSION_NAME, VK_KHR_MAINTENANCE2_SPEC_VERSION },
    { VK_KHR_MAINTENANCE3_EXTENSION_NAME, VK_KHR_MAINTENANCE3_SPEC_VERSION },
    { VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_SPEC_VERSION },
    { VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, VK_KHR_GET_MEMORY_REQUIREMENTS_2_SPEC_VERSION },
    { VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, VK_KHR_BIND_MEMORY_2_SPEC_VERSION },
    { VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME, VK_KHR_DRIVER_PROPERTIES_SPEC_VERSION },
    { VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, VK_KHR_IMAGE_FORMAT_LIST_SPEC_VERSION },
    { VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME, VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_SPEC_VERSION },
    { VK_KHR_RELAXED_BLOCK_LAYOUT_EXTENSION_NAME, VK_KHR_RELAXED_BLOCK_LAYOUT_SPEC_VERSION },
    { VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VK_EXT_PROVOKING_VERTEX_SPEC_VERSION },
};

/* ============================================================================
 * Vulkan API Implementations
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumerateInstanceVersion(uint32_t* pApiVersion) {
    if (pApiVersion) *pApiVersion = VK_API_VERSION_1_2;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumerateInstanceExtensionProperties(
    const char*, uint32_t* pCount, VkExtensionProperties* pProps) {
    uint32_t total = static_cast<uint32_t>(sizeof(kInstanceExtensions) / sizeof(kInstanceExtensions[0]));
    if (!pProps) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    std::memcpy(pProps, kInstanceExtensions, n * sizeof(VkExtensionProperties));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumerateInstanceLayerProperties(uint32_t* pCount, VkLayerProperties*) {
    *pCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateInstance(
    const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* pInstance) {
    auto* inst = new VgpuInstance();
    set_loader_magic_value(inst);

    if (!inst->channel.connect_all()) {
        std::cerr << "[vgpu-icd] failed to connect to vgpu_drm / vgpu-vk.sock\n";
        delete inst;
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    /* Fetch host physical device properties */
    ByteWriter w;
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    if (!inst->channel.call_sync(VGPU_VK_OP_GET_PHYS_INFO, w, vkr, reply) || vkr != VK_SUCCESS) {
        delete inst;
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    ByteReader r(reply.data(), reply.size());
    auto& pd = inst->phys_dev;
    set_loader_magic_value(&pd);
    pd.instance = inst;
    r.read_pod(pd.props);
    r.read_pod(pd.feats);
    r.read_pod(pd.mem_props);
    pd.queue_families = r.read_array<VkQueueFamilyProperties>();
    pd.host_ptr_mem_type_bits = r.read_u32();
    pd.has_ext_host_memory = r.read_u32() != 0;

    /* Expose 2 clean virtual memory types on guest:
     *   type 0: DEVICE_LOCAL (native Host MTLHeap -> supports OPTIMAL textures & buffers)
     *   type 1: HOST_VISIBLE | HOST_COHERENT (zero-copy nvdimm -> VK_EXT_external_memory_host)
     * This prevents OPTIMAL images from binding to buffer-only HOST_POINTER allocations
     * on KosmicKrisp (which otherwise exposes a single unified type 0x0f). */
    VkDeviceSize host_heap_sz = pd.mem_props.memoryHeapCount > 0
        ? pd.mem_props.memoryHeaps[0].size
        : (4ULL * 1024ULL * 1024ULL * 1024ULL);
    pd.mem_props.memoryHeapCount = 2;
    pd.mem_props.memoryHeaps[0] = { host_heap_sz, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    pd.mem_props.memoryHeaps[1] = { VGPU_SHM_POOL_DEFAULT_SIZE, 0 };
    pd.mem_props.memoryTypeCount = 2;
    pd.mem_props.memoryTypes[0] = { VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0 };
    pd.mem_props.memoryTypes[1] = { VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1 };

    /* Clamp reported API version to 1.2 so apps match our ICD entry points cleanly */
    if (pd.props.apiVersion > VK_API_VERSION_1_2) {
        pd.props.apiVersion = VK_API_VERSION_1_2;
    }
    /* Append "(vgpu-wayland)" marker so vulkaninfo clearly identifies host GPU */
    std::string dname(pd.props.deviceName);
    if (dname.find("vgpu") == std::string::npos) {
        dname += " (VgpuHost)";
        std::strncpy(pd.props.deviceName, dname.c_str(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1);
        pd.props.deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1] = '\0';
    }
    inst->phys_loaded = true;
    *pInstance = to_handle<VkInstance>(inst);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyInstance(VkInstance instance, const VkAllocationCallbacks*) {
    if (!instance) return;
    delete from_handle<VgpuInstance>(instance);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pDevices) {
    auto* inst = from_handle<VgpuInstance>(instance);
    if (!pDevices) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount == 0) return VK_INCOMPLETE;
    pDevices[0] = to_handle<VkPhysicalDevice>(&inst->phys_dev);
    *pCount = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* pProps) {
    *pProps = from_handle<VgpuPhysicalDevice>(pd)->props;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* pProps) {
    auto* vpd = from_handle<VgpuPhysicalDevice>(pd);
    pProps->properties = vpd->props;
    constexpr VkDeviceSize kMaxAllocSize = 1ULL * 1024ULL * 1024ULL * 1024ULL; /* 1 GiB */
    constexpr uint32_t kMaxPerSetDesc = 1024;
    for (auto* p = static_cast<VkBaseOutStructure*>(pProps->pNext); p != nullptr; p = p->pNext) {
        switch (p->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES: {
                auto* dp = reinterpret_cast<VkPhysicalDeviceDriverProperties*>(p);
                dp->driverID = VK_DRIVER_ID_MESA_KOSMICKRISP;
                std::strncpy(dp->driverName, "vgpu-wayland", VK_MAX_DRIVER_NAME_SIZE - 1);
                dp->driverName[VK_MAX_DRIVER_NAME_SIZE - 1] = '\0';
                std::strncpy(dp->driverInfo, "Hypervisor-decoupled Vulkan -> Apple Metal", VK_MAX_DRIVER_INFO_SIZE - 1);
                dp->driverInfo[VK_MAX_DRIVER_INFO_SIZE - 1] = '\0';
                dp->conformanceVersion = {1, 2, 0, 0};
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES: {
                auto* m3 = reinterpret_cast<VkPhysicalDeviceMaintenance3Properties*>(p);
                m3->maxPerSetDescriptors = kMaxPerSetDesc;
                m3->maxMemoryAllocationSize = kMaxAllocSize;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES: {
                auto* sg = reinterpret_cast<VkPhysicalDeviceSubgroupProperties*>(p);
                sg->subgroupSize = 32;
                sg->supportedStages = VK_SHADER_STAGE_ALL;
                sg->supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT |
                                          VK_SUBGROUP_FEATURE_VOTE_BIT |
                                          VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
                                          VK_SUBGROUP_FEATURE_BALLOT_BIT |
                                          VK_SUBGROUP_FEATURE_SHUFFLE_BIT |
                                          VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT |
                                          VK_SUBGROUP_FEATURE_QUAD_BIT;
                sg->quadOperationsInAllStages = VK_TRUE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES: {
                auto* mv = reinterpret_cast<VkPhysicalDeviceMultiviewProperties*>(p);
                mv->maxMultiviewViewCount = 6;
                mv->maxMultiviewInstanceIndex = 0x7fffffff;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES: {
                auto* pc = reinterpret_cast<VkPhysicalDevicePointClippingProperties*>(p);
                pc->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES: {
                auto* id = reinterpret_cast<VkPhysicalDeviceIDProperties*>(p);
                std::memset(id->deviceUUID, 0x56, sizeof(id->deviceUUID));
                std::memset(id->driverUUID, 0x47, sizeof(id->driverUUID));
                std::memset(id->deviceLUID, 0, sizeof(id->deviceLUID));
                id->deviceNodeMask = 1;
                id->deviceLUIDValid = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES: {
                auto* dr = reinterpret_cast<VkPhysicalDeviceDepthStencilResolveProperties*>(p);
                dr->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                dr->supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                dr->independentResolveNone = VK_FALSE;
                dr->independentResolve = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES: {
                auto* v11 = reinterpret_cast<VkPhysicalDeviceVulkan11Properties*>(p);
                std::memset(v11->deviceUUID, 0x56, sizeof(v11->deviceUUID));
                std::memset(v11->driverUUID, 0x47, sizeof(v11->driverUUID));
                v11->deviceNodeMask = 1;
                v11->deviceLUIDValid = VK_FALSE;
                v11->subgroupSize = 32;
                v11->subgroupSupportedStages = VK_SHADER_STAGE_ALL;
                v11->subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT |
                                                   VK_SUBGROUP_FEATURE_VOTE_BIT |
                                                   VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
                                                   VK_SUBGROUP_FEATURE_BALLOT_BIT |
                                                   VK_SUBGROUP_FEATURE_SHUFFLE_BIT |
                                                   VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT |
                                                   VK_SUBGROUP_FEATURE_QUAD_BIT;
                v11->subgroupQuadOperationsInAllStages = VK_TRUE;
                v11->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
                v11->maxMultiviewViewCount = 6;
                v11->maxMultiviewInstanceIndex = 0x7fffffff;
                v11->protectedNoFault = VK_FALSE;
                v11->maxPerSetDescriptors = kMaxPerSetDesc;
                v11->maxMemoryAllocationSize = kMaxAllocSize;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES: {
                auto* v12 = reinterpret_cast<VkPhysicalDeviceVulkan12Properties*>(p);
                v12->driverID = VK_DRIVER_ID_MESA_KOSMICKRISP;
                std::strncpy(v12->driverName, "vgpu-wayland", VK_MAX_DRIVER_NAME_SIZE - 1);
                v12->driverName[VK_MAX_DRIVER_NAME_SIZE - 1] = '\0';
                std::strncpy(v12->driverInfo, "Hypervisor-decoupled Vulkan -> Apple Metal", VK_MAX_DRIVER_INFO_SIZE - 1);
                v12->driverInfo[VK_MAX_DRIVER_INFO_SIZE - 1] = '\0';
                v12->conformanceVersion = {1, 2, 0, 0};
                v12->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                v12->supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                v12->maxTimelineSemaphoreValueDifference = 0x7fffffffULL;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_PROPERTIES_EXT: {
                auto* pv = reinterpret_cast<VkPhysicalDeviceProvokingVertexPropertiesEXT*>(p);
                pv->provokingVertexModePerPipeline = VK_TRUE;
                pv->transformFeedbackPreservesTriangleFanProvokingVertex = VK_TRUE;
                break;
            }
            default:
                break;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* pFeats) {
    *pFeats = from_handle<VgpuPhysicalDevice>(pd)->feats;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* pFeats) {
    pFeats->features = from_handle<VgpuPhysicalDevice>(pd)->feats;
    for (auto* p = static_cast<VkBaseOutStructure*>(pFeats->pNext); p != nullptr; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT) {
            auto* pv = reinterpret_cast<VkPhysicalDeviceProvokingVertexFeaturesEXT*>(p);
            pv->provokingVertexLast = VK_TRUE;
            pv->transformFeedbackPreservesProvokingVertex = VK_FALSE;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* pProps) {
    *pProps = from_handle<VgpuPhysicalDevice>(pd)->mem_props;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* pProps) {
    pProps->memoryProperties = from_handle<VgpuPhysicalDevice>(pd)->mem_props;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice pd, uint32_t* pCount, VkQueueFamilyProperties* pProps) {
    const auto& qfs = from_handle<VgpuPhysicalDevice>(pd)->queue_families;
    uint32_t total = static_cast<uint32_t>(qfs.size());
    if (!pProps) { *pCount = total; return; }
    uint32_t n = std::min(*pCount, total);
    std::memcpy(pProps, qfs.data(), n * sizeof(VkQueueFamilyProperties));
    *pCount = n;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice pd, uint32_t* pCount, VkQueueFamilyProperties2* pProps) {
    const auto& qfs = from_handle<VgpuPhysicalDevice>(pd)->queue_families;
    uint32_t total = static_cast<uint32_t>(qfs.size());
    if (!pProps) { *pCount = total; return; }
    uint32_t n = std::min(*pCount, total);
    for (uint32_t i = 0; i < n; ++i) pProps[i].queueFamilyProperties = qfs[i];
    *pCount = n;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceFormatProperties(
    VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties* pProps) {
    auto* vpd = from_handle<VgpuPhysicalDevice>(pd);
    ByteWriter w;
    w.write_u32(static_cast<uint32_t>(fmt));
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    if (vpd->instance->channel.call_sync(VGPU_VK_OP_GET_FORMAT_PROPS, w, vkr, reply)) {
        ByteReader r(reply.data(), reply.size());
        r.read_pod(*pProps);
    } else {
        std::memset(pProps, 0, sizeof(*pProps));
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties2* pProps) {
    vgpu_GetPhysicalDeviceFormatProperties(pd, fmt, &pProps->formatProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice pd, VkFormat fmt, VkImageType itype, VkImageTiling tiling,
    VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties* pProps) {
    auto* vpd = from_handle<VgpuPhysicalDevice>(pd);
    ByteWriter w;
    w.write_u32(static_cast<uint32_t>(fmt));
    w.write_u32(static_cast<uint32_t>(itype));
    w.write_u32(static_cast<uint32_t>(tiling));
    w.write_u32(usage);
    w.write_u32(flags);
    int32_t vkr = VK_ERROR_FORMAT_NOT_SUPPORTED;
    std::vector<uint8_t> reply;
    if (vpd->instance->channel.call_sync(VGPU_VK_OP_GET_IMAGE_FORMAT_PROPS, w, vkr, reply)) {
        ByteReader r(reply.data(), reply.size());
        r.read_pod(*pProps);
    }
    return static_cast<VkResult>(vkr);
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice, VkFormat, VkImageType, VkSampleCountFlagBits, VkImageUsageFlags,
    VkImageTiling, uint32_t* pPropertyCount, VkSparseImageFormatProperties*) {
    if (pPropertyCount) *pPropertyCount = 0;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceSparseImageFormatProperties2(
    VkPhysicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2*,
    uint32_t* pPropertyCount, VkSparseImageFormatProperties2*) {
    if (pPropertyCount) *pPropertyCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2* pInfo, VkImageFormatProperties2* pProps) {
    return vgpu_GetPhysicalDeviceImageFormatProperties(
        pd, pInfo->format, pInfo->type, pInfo->tiling, pInfo->usage, pInfo->flags, &pProps->imageFormatProperties);
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice, const VkPhysicalDeviceExternalBufferInfo*, VkExternalBufferProperties* pProps) {
    if (pProps) std::memset(&pProps->externalMemoryProperties, 0, sizeof(pProps->externalMemoryProperties));
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice, const VkPhysicalDeviceExternalSemaphoreInfo*, VkExternalSemaphoreProperties* pProps) {
    if (pProps) {
        pProps->exportFromImportedHandleTypes = 0;
        pProps->compatibleHandleTypes = 0;
        pProps->externalSemaphoreFeatures = 0;
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice, const VkPhysicalDeviceExternalFenceInfo*, VkExternalFenceProperties* pProps) {
    if (pProps) {
        pProps->exportFromImportedHandleTypes = 0;
        pProps->compatibleHandleTypes = 0;
        pProps->externalFenceFeatures = 0;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t* pGroupCount, VkPhysicalDeviceGroupProperties* pProps) {
    auto* inst = from_handle<VgpuInstance>(instance);
    if (!pProps) { *pGroupCount = 1; return VK_SUCCESS; }
    if (*pGroupCount == 0) return VK_INCOMPLETE;
    pProps[0].physicalDeviceCount = 1;
    pProps[0].physicalDevices[0] = to_handle<VkPhysicalDevice>(&inst->phys_dev);
    pProps[0].subsetAllocation = VK_FALSE;
    *pGroupCount = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice, const char*, uint32_t* pCount, VkExtensionProperties* pProps) {
    uint32_t total = static_cast<uint32_t>(sizeof(kDeviceExtensions) / sizeof(kDeviceExtensions[0]));
    if (!pProps) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    std::memcpy(pProps, kDeviceExtensions, n * sizeof(VkExtensionProperties));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EnumerateDeviceLayerProperties(
    VkPhysicalDevice, uint32_t* pCount, VkLayerProperties*) {
    *pCount = 0;
    return VK_SUCCESS;
}

/* ============================================================================
 * Device & Queue
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateDevice(
    VkPhysicalDevice pd, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* pDevice) {
    auto* vpd = from_handle<VgpuPhysicalDevice>(pd);
    auto* dev = new VgpuDevice();
    set_loader_magic_value(dev);
    dev->instance = vpd->instance;
    dev->phys = vpd;
    dev->id = alloc_id();
    set_loader_magic_value(&dev->queue);
    dev->queue.device = dev;

    ByteWriter w;
    w.write_u64(dev->id);
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    if (!dev->instance->channel.call_sync(VGPU_VK_OP_CREATE_DEVICE, w, vkr, reply) || vkr != VK_SUCCESS) {
        delete dev;
        return vkr ? static_cast<VkResult>(vkr) : VK_ERROR_INITIALIZATION_FAILED;
    }
    ByteReader r(reply.data(), reply.size());
    dev->host_ptr_mem_type_bits = r.read_u32();

    *pDevice = to_handle<VkDevice>(dev);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyDevice(VkDevice device, const VkAllocationCallbacks*) {
    if (!device) return;
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    dev->instance->channel.call_sync(VGPU_VK_OP_DESTROY_DEVICE, w, vkr, reply);
    delete dev;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t idx, VkQueue* pQueue) {
    auto* dev = from_handle<VgpuDevice>(device);
    dev->queue.family_index = family;
    dev->queue.queue_index = idx;
    *pQueue = to_handle<VkQueue>(&dev->queue);
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue) {
    vgpu_GetDeviceQueue(device, pQueueInfo ? pQueueInfo->queueFamilyIndex : 0,
                        pQueueInfo ? pQueueInfo->queueIndex : 0, pQueue);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_DeviceWaitIdle(VkDevice device) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    int32_t vkr = VK_SUCCESS;
    std::vector<uint8_t> reply;
    dev->instance->channel.call_sync(VGPU_VK_OP_DEVICE_WAIT_IDLE, w, vkr, reply);
    return static_cast<VkResult>(vkr);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_QueueWaitIdle(VkQueue queue) {
    auto* q = from_handle<VgpuQueue>(queue);
    ByteWriter w;
    w.write_u64(q->device->id);
    int32_t vkr = VK_SUCCESS;
    std::vector<uint8_t> reply;
    q->device->instance->channel.call_sync(VGPU_VK_OP_QUEUE_WAIT_IDLE, w, vkr, reply);
    return static_cast<VkResult>(vkr);
}

/* ============================================================================
 * Memory (Zero-Copy nvdimm DIRECT_SHM <-> VK_EXT_external_memory_host)
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_AllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo* pInfo, const VkAllocationCallbacks*, VkDeviceMemory* pMemory) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* mem = new VgpuMemory();
    mem->id = alloc_id();
    mem->device = dev;
    mem->size = pInfo->allocationSize;
    mem->mem_type = pInfo->memoryTypeIndex;

    uint32_t prop_flags = 0;
    if (pInfo->memoryTypeIndex < dev->phys->mem_props.memoryTypeCount) {
        prop_flags = dev->phys->mem_props.memoryTypes[pInfo->memoryTypeIndex].propertyFlags;
    }

    uint64_t effective_size = pInfo->allocationSize;
    uint64_t shm_offset = 0;
    if ((prop_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && dev->phys->has_ext_host_memory) {
        if (!dev->instance->channel.alloc_direct_shm(pInfo->allocationSize, mem->shm_bo)) {
            delete mem;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        mem->is_shm = true;
        effective_size = mem->shm_bo.size; /* 16 KiB aligned */
        shm_offset = mem->shm_bo.shm_offset;
    }

    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(mem->id);
    w.write_u64(effective_size);
    w.write_u32(mem->mem_type);
    w.write_u32(mem->is_shm ? 1u : 0u);
    w.write_u64(shm_offset);

    int32_t vkr = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    std::vector<uint8_t> reply;
    if (!dev->instance->channel.call_sync(VGPU_VK_OP_ALLOCATE_MEMORY, w, vkr, reply) || vkr != VK_SUCCESS) {
        if (mem->is_shm) dev->instance->channel.free_direct_shm(mem->shm_bo);
        delete mem;
        return static_cast<VkResult>(vkr);
    }

    *pMemory = to_handle<VkDeviceMemory>(mem);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_FreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks*) {
    if (!memory) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* mem = from_handle<VgpuMemory>(memory);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(mem->id);
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    dev->instance->channel.call_sync(VGPU_VK_OP_FREE_MEMORY, w, vkr, reply);
    if (mem->is_shm) dev->instance->channel.free_direct_shm(mem->shm_bo);
    delete mem;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_MapMemory(
    VkDevice, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void** ppData) {
    auto* mem = from_handle<VgpuMemory>(memory);
    if (!mem->is_shm || !mem->shm_bo.mapped) return VK_ERROR_MEMORY_MAP_FAILED;
    *ppData = mem->shm_bo.mapped + offset;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_UnmapMemory(VkDevice, VkDeviceMemory) {
    std::atomic_thread_fence(std::memory_order_release);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_FlushMappedMemoryRanges(VkDevice, uint32_t, const VkMappedMemoryRange*) {
    std::atomic_thread_fence(std::memory_order_release);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_InvalidateMappedMemoryRanges(VkDevice, uint32_t, const VkMappedMemoryRange*) {
    std::atomic_thread_fence(std::memory_order_acquire);
    return VK_SUCCESS;
}

/* ============================================================================
 * Buffers, Images, Views, Samplers
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateBuffer(
    VkDevice device, const VkBufferCreateInfo* pInfo, const VkAllocationCallbacks*, VkBuffer* pBuffer) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* buf = new VgpuBuffer();
    buf->id = alloc_id();

    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(buf->id);
    w.write_u32(pInfo->flags);
    w.write_u64(pInfo->size);
    w.write_u32(pInfo->usage);
    w.write_u32(static_cast<uint32_t>(pInfo->sharingMode));

    int32_t vkr = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    std::vector<uint8_t> reply;
    if (!dev->instance->channel.call_sync(VGPU_VK_OP_CREATE_BUFFER, w, vkr, reply) || vkr != VK_SUCCESS) {
        delete buf;
        return static_cast<VkResult>(vkr);
    }
    ByteReader r(reply.data(), reply.size());
    r.read_pod(buf->mem_req);
    buf->mem_req.memoryTypeBits = 0x3u; /* Both DEVICE_LOCAL (0) and HOST_VISIBLE nvdimm (1) */
    *pBuffer = to_handle<VkBuffer>(buf);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks*) {
    if (!buffer) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* buf = from_handle<VgpuBuffer>(buffer);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(buf->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_BUFFER, w);
    delete buf;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetBufferMemoryRequirements(VkDevice, VkBuffer buffer, VkMemoryRequirements* pReq) {
    *pReq = from_handle<VgpuBuffer>(buffer)->mem_req;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetBufferMemoryRequirements2(
    VkDevice dev, const VkBufferMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pReq) {
    vgpu_GetBufferMemoryRequirements(dev, pInfo->buffer, &pReq->memoryRequirements);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_BindBufferMemory(
    VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(buf_id(buffer));
    w.write_u64(mem_id(memory));
    w.write_u64(offset);
    dev->instance->channel.call_async(VGPU_VK_OP_BIND_BUFFER_MEMORY, w);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_BindBufferMemory2(
    VkDevice dev, uint32_t count, const VkBindBufferMemoryInfo* pInfos) {
    for (uint32_t i = 0; i < count; ++i) {
        VkResult r = vgpu_BindBufferMemory(dev, pInfos[i].buffer, pInfos[i].memory, pInfos[i].memoryOffset);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

static VkResult create_image_internal(
    VgpuDevice* dev, const VkImageCreateInfo* pInfo, uint64_t host_resource_id, VgpuImage** out_img) {
    auto* img = new VgpuImage();
    img->id = alloc_id();
    img->host_resource_id = host_resource_id;
    img->owned_by_swapchain = (host_resource_id != 0);

    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(img->id);
    w.write_u64(host_resource_id);
    w.write_u32(pInfo->flags);
    w.write_u32(static_cast<uint32_t>(pInfo->imageType));
    w.write_u32(static_cast<uint32_t>(pInfo->format));
    w.write_pod(pInfo->extent);
    w.write_u32(pInfo->mipLevels);
    w.write_u32(pInfo->arrayLayers);
    w.write_u32(static_cast<uint32_t>(pInfo->samples));
    w.write_u32(static_cast<uint32_t>(pInfo->tiling));
    w.write_u32(pInfo->usage);
    w.write_u32(static_cast<uint32_t>(pInfo->sharingMode));
    w.write_u32(static_cast<uint32_t>(pInfo->initialLayout));

    int32_t vkr = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    std::vector<uint8_t> reply;
    if (!dev->instance->channel.call_sync(VGPU_VK_OP_CREATE_IMAGE, w, vkr, reply) || vkr != VK_SUCCESS) {
        delete img;
        return static_cast<VkResult>(vkr);
    }
    ByteReader r(reply.data(), reply.size());
    r.read_pod(img->mem_req);
    /* OPTIMAL images require native Host MTLHeap (type 0); LINEAR images also allow zero-copy nvdimm (type 1) */
    img->mem_req.memoryTypeBits = (pInfo->tiling == VK_IMAGE_TILING_LINEAR) ? 0x3u : 0x1u;
    *out_img = img;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateImage(
    VkDevice device, const VkImageCreateInfo* pInfo, const VkAllocationCallbacks*, VkImage* pImage) {
    VgpuImage* img = nullptr;
    VkResult r = create_image_internal(from_handle<VgpuDevice>(device), pInfo, 0, &img);
    if (r == VK_SUCCESS) *pImage = to_handle<VkImage>(img);
    return r;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks*) {
    if (!image) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* img = from_handle<VgpuImage>(image);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(img->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_IMAGE, w);
    delete img;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetImageMemoryRequirements(VkDevice, VkImage image, VkMemoryRequirements* pReq) {
    *pReq = from_handle<VgpuImage>(image)->mem_req;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetImageMemoryRequirements2(
    VkDevice dev, const VkImageMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pReq) {
    vgpu_GetImageMemoryRequirements(dev, pInfo->image, &pReq->memoryRequirements);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_BindImageMemory(
    VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(img_id(image));
    w.write_u64(mem_id(memory));
    w.write_u64(offset);
    dev->instance->channel.call_async(VGPU_VK_OP_BIND_IMAGE_MEMORY, w);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_BindImageMemory2(
    VkDevice dev, uint32_t count, const VkBindImageMemoryInfo* pInfos) {
    for (uint32_t i = 0; i < count; ++i) {
        VkResult r = vgpu_BindImageMemory(dev, pInfos[i].image, pInfos[i].memory, pInfos[i].memoryOffset);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetImageSubresourceLayout(
    VkDevice device, VkImage image, const VkImageSubresource* pSub, VkSubresourceLayout* pLayout) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(img_id(image));
    w.write_pod(*pSub);
    int32_t vkr = 0;
    std::vector<uint8_t> reply;
    if (dev->instance->channel.call_sync(VGPU_VK_OP_GET_IMAGE_SUBRESOURCE_LAYOUT, w, vkr, reply)) {
        ByteReader r(reply.data(), reply.size());
        r.read_pod(*pLayout);
    } else {
        std::memset(pLayout, 0, sizeof(*pLayout));
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateImageView(
    VkDevice device, const VkImageViewCreateInfo* pInfo, const VkAllocationCallbacks*, VkImageView* pView) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u64(img_id(pInfo->image));
    w.write_u32(pInfo->flags);
    w.write_u32(static_cast<uint32_t>(pInfo->viewType));
    w.write_u32(static_cast<uint32_t>(pInfo->format));
    w.write_pod(pInfo->components);
    w.write_pod(pInfo->subresourceRange);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_IMAGE_VIEW, w);
    *pView = to_handle<VkImageView>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks*) {
    if (!view) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(view);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_IMAGE_VIEW, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateSampler(
    VkDevice device, const VkSamplerCreateInfo* pInfo, const VkAllocationCallbacks*, VkSampler* pSampler) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    w.write_u32(static_cast<uint32_t>(pInfo->magFilter));
    w.write_u32(static_cast<uint32_t>(pInfo->minFilter));
    w.write_u32(static_cast<uint32_t>(pInfo->mipmapMode));
    w.write_u32(static_cast<uint32_t>(pInfo->addressModeU));
    w.write_u32(static_cast<uint32_t>(pInfo->addressModeV));
    w.write_u32(static_cast<uint32_t>(pInfo->addressModeW));
    w.write_f32(pInfo->mipLodBias);
    w.write_u32(pInfo->anisotropyEnable);
    w.write_f32(pInfo->maxAnisotropy);
    w.write_u32(pInfo->compareEnable);
    w.write_u32(static_cast<uint32_t>(pInfo->compareOp));
    w.write_f32(pInfo->minLod);
    w.write_f32(pInfo->maxLod);
    w.write_u32(static_cast<uint32_t>(pInfo->borderColor));
    w.write_u32(pInfo->unnormalizedCoordinates);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_SAMPLER, w);
    *pSampler = to_handle<VkSampler>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks*) {
    if (!sampler) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(sampler);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_SAMPLER, w);
    delete h;
}

/* ============================================================================
 * Shaders, RenderPass, Framebuffer, Descriptors, Pipelines
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* pInfo, const VkAllocationCallbacks*, VkShaderModule* pModule) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_array(pInfo->pCode, static_cast<uint32_t>(pInfo->codeSize / sizeof(uint32_t)));
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_SHADER_MODULE, w);
    *pModule = to_handle<VkShaderModule>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyShaderModule(VkDevice device, VkShaderModule mod, const VkAllocationCallbacks*) {
    if (!mod) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(mod);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_SHADER_MODULE, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* pInfo, const VkAllocationCallbacks*, VkRenderPass* pRP) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    w.write_array(pInfo->pAttachments, pInfo->attachmentCount);
    w.write_u32(pInfo->subpassCount);
    for (uint32_t i = 0; i < pInfo->subpassCount; ++i) {
        const auto& sp = pInfo->pSubpasses[i];
        w.write_u32(sp.flags);
        w.write_u32(static_cast<uint32_t>(sp.pipelineBindPoint));
        w.write_array(sp.pInputAttachments, sp.inputAttachmentCount);
        w.write_array(sp.pColorAttachments, sp.colorAttachmentCount);
        w.write_array(sp.pResolveAttachments, sp.pResolveAttachments ? sp.colorAttachmentCount : 0u);
        w.write_u8(sp.pDepthStencilAttachment ? 1u : 0u);
        if (sp.pDepthStencilAttachment) w.write_pod(*sp.pDepthStencilAttachment);
        w.write_array(sp.pPreserveAttachments, sp.preserveAttachmentCount);
    }
    w.write_array(pInfo->pDependencies, pInfo->dependencyCount);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_RENDER_PASS, w);
    *pRP = to_handle<VkRenderPass>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks*) {
    if (!rp) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(rp);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_RENDER_PASS, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* pInfo, const VkAllocationCallbacks*, VkFramebuffer* pFB) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    std::vector<uint64_t> iv_ids;
    iv_ids.reserve(pInfo->attachmentCount);
    for (uint32_t i = 0; i < pInfo->attachmentCount; ++i) iv_ids.push_back(handle_id(pInfo->pAttachments[i]));

    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u64(handle_id(pInfo->renderPass));
    w.write_u32(pInfo->flags);
    w.write_array(iv_ids.data(), static_cast<uint32_t>(iv_ids.size()));
    w.write_u32(pInfo->width);
    w.write_u32(pInfo->height);
    w.write_u32(pInfo->layers);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_FRAMEBUFFER, w);
    *pFB = to_handle<VkFramebuffer>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyFramebuffer(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks*) {
    if (!fb) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(fb);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_FRAMEBUFFER, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo* pInfo, const VkAllocationCallbacks*, VkDescriptorSetLayout* pDSL) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    w.write_u32(pInfo->bindingCount);
    for (uint32_t i = 0; i < pInfo->bindingCount; ++i) {
        const auto& b = pInfo->pBindings[i];
        w.write_u32(b.binding);
        w.write_u32(static_cast<uint32_t>(b.descriptorType));
        w.write_u32(b.descriptorCount);
        w.write_u32(b.stageFlags);
        std::vector<uint64_t> sids;
        if (b.pImmutableSamplers) {
            for (uint32_t j = 0; j < b.descriptorCount; ++j) sids.push_back(handle_id(b.pImmutableSamplers[j]));
        }
        w.write_array(sids.data(), static_cast<uint32_t>(sids.size()));
    }
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_DESCRIPTOR_SET_LAYOUT, w);
    *pDSL = to_handle<VkDescriptorSetLayout>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout dsl, const VkAllocationCallbacks*) {
    if (!dsl) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(dsl);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_DESCRIPTOR_SET_LAYOUT, w);
    delete h;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetDescriptorSetLayoutSupport(
    VkDevice, const VkDescriptorSetLayoutCreateInfo*, VkDescriptorSetLayoutSupport* pSupport) {
    if (pSupport) pSupport->supported = VK_TRUE;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateDescriptorPool(
    VkDevice device, const VkDescriptorPoolCreateInfo* pInfo, const VkAllocationCallbacks*, VkDescriptorPool* pDP) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    w.write_u32(pInfo->maxSets);
    w.write_array(pInfo->pPoolSizes, pInfo->poolSizeCount);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_DESCRIPTOR_POOL, w);
    *pDP = to_handle<VkDescriptorPool>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyDescriptorPool(VkDevice device, VkDescriptorPool dp, const VkAllocationCallbacks*) {
    if (!dp) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(dp);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_DESCRIPTOR_POOL, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_ResetDescriptorPool(VkDevice device, VkDescriptorPool dp, VkDescriptorPoolResetFlags flags) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(handle_id(dp));
    w.write_u32(flags);
    dev->instance->channel.call_async(VGPU_VK_OP_RESET_DESCRIPTOR_POOL, w);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_AllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo* pInfo, VkDescriptorSet* pSets) {
    auto* dev = from_handle<VgpuDevice>(device);
    std::vector<uint64_t> lids, ds_ids;
    std::vector<VgpuHandle*> handles;
    lids.reserve(pInfo->descriptorSetCount);
    ds_ids.reserve(pInfo->descriptorSetCount);
    handles.reserve(pInfo->descriptorSetCount);
    for (uint32_t i = 0; i < pInfo->descriptorSetCount; ++i) {
        lids.push_back(handle_id(pInfo->pSetLayouts[i]));
        auto* h = new VgpuHandle{alloc_id()};
        handles.push_back(h);
        ds_ids.push_back(h->id);
    }
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(handle_id(pInfo->descriptorPool));
    w.write_array(lids.data(), static_cast<uint32_t>(lids.size()));
    w.write_array(ds_ids.data(), static_cast<uint32_t>(ds_ids.size()));

    int32_t vkr = VK_ERROR_OUT_OF_POOL_MEMORY;
    std::vector<uint8_t> reply;
    if (!dev->instance->channel.call_sync(VGPU_VK_OP_ALLOCATE_DESCRIPTOR_SETS, w, vkr, reply) ||
        vkr != VK_SUCCESS) {
        for (auto* h : handles) delete h;
        for (uint32_t i = 0; i < pInfo->descriptorSetCount; ++i) pSets[i] = VK_NULL_HANDLE;
        return static_cast<VkResult>(vkr);
    }
    for (uint32_t i = 0; i < pInfo->descriptorSetCount; ++i) {
        pSets[i] = to_handle<VkDescriptorSet>(handles[i]);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_FreeDescriptorSets(
    VkDevice device, VkDescriptorPool dp, uint32_t count, const VkDescriptorSet* pSets) {
    auto* dev = from_handle<VgpuDevice>(device);
    std::vector<uint64_t> ids;
    for (uint32_t i = 0; i < count; ++i) {
        if (pSets[i]) {
            auto* h = from_handle<VgpuHandle>(pSets[i]);
            ids.push_back(h->id);
            delete h;
        }
    }
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(handle_id(dp));
    w.write_array(ids.data(), static_cast<uint32_t>(ids.size()));
    dev->instance->channel.call_async(VGPU_VK_OP_FREE_DESCRIPTOR_SETS, w);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_UpdateDescriptorSets(
    VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet* pWrites, uint32_t, const VkCopyDescriptorSet*) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u32(writeCount);
    for (uint32_t i = 0; i < writeCount; ++i) {
        const auto& wr = pWrites[i];
        w.write_u64(handle_id(wr.dstSet));
        w.write_u32(wr.dstBinding);
        w.write_u32(wr.dstArrayElement);
        w.write_u32(wr.descriptorCount);
        w.write_u32(static_cast<uint32_t>(wr.descriptorType));
        if (wr.pImageInfo && (
                wr.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                wr.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                wr.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                wr.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                wr.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)) {
            w.write_u32(1);
            w.write_u32(wr.descriptorCount);
            for (uint32_t j = 0; j < wr.descriptorCount; ++j) {
                w.write_u64(handle_id(wr.pImageInfo[j].sampler));
                w.write_u64(handle_id(wr.pImageInfo[j].imageView));
                w.write_u32(static_cast<uint32_t>(wr.pImageInfo[j].imageLayout));
            }
        } else if (wr.pBufferInfo) {
            w.write_u32(2);
            w.write_u32(wr.descriptorCount);
            for (uint32_t j = 0; j < wr.descriptorCount; ++j) {
                w.write_u64(buf_id(wr.pBufferInfo[j].buffer));
                w.write_u64(wr.pBufferInfo[j].offset);
                w.write_u64(wr.pBufferInfo[j].range);
            }
        } else {
            w.write_u32(0);
        }
    }
    dev->instance->channel.call_async(VGPU_VK_OP_UPDATE_DESCRIPTOR_SETS, w);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo* pInfo, const VkAllocationCallbacks*, VkPipelineLayout* pPL) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    std::vector<uint64_t> dsls;
    for (uint32_t i = 0; i < pInfo->setLayoutCount; ++i) dsls.push_back(handle_id(pInfo->pSetLayouts[i]));
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    w.write_array(dsls.data(), static_cast<uint32_t>(dsls.size()));
    w.write_array(pInfo->pPushConstantRanges, pInfo->pushConstantRangeCount);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_PIPELINE_LAYOUT, w);
    *pPL = to_handle<VkPipelineLayout>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyPipelineLayout(VkDevice device, VkPipelineLayout pl, const VkAllocationCallbacks*) {
    if (!pl) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(pl);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_PIPELINE_LAYOUT, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreatePipelineCache(
    VkDevice, const VkPipelineCacheCreateInfo*, const VkAllocationCallbacks*, VkPipelineCache* pCache) {
    *pCache = to_handle<VkPipelineCache>(new VgpuHandle{alloc_id()});
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyPipelineCache(VkDevice, VkPipelineCache cache, const VkAllocationCallbacks*) {
    if (cache) delete from_handle<VgpuHandle>(cache);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPipelineCacheData(VkDevice, VkPipelineCache, size_t* pSize, void*) {
    if (pSize) *pSize = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* pInfos,
    const VkAllocationCallbacks*, VkPipeline* pPipes) {
    auto* dev = from_handle<VgpuDevice>(device);
    for (uint32_t idx = 0; idx < count; ++idx) {
        const auto& ci = pInfos[idx];
        auto* h = new VgpuHandle{alloc_id()};
        ByteWriter w;
        w.write_u64(dev->id);
        w.write_u64(h->id);
        w.write_u32(ci.flags);

        w.write_u32(ci.stageCount);
        for (uint32_t i = 0; i < ci.stageCount; ++i) {
            const auto& st = ci.pStages[i];
            w.write_u32(st.flags);
            w.write_u32(static_cast<uint32_t>(st.stage));
            w.write_u64(handle_id(st.module));
            w.write_string(st.pName);
            w.write_u8(st.pSpecializationInfo ? 1u : 0u);
            if (st.pSpecializationInfo) {
                w.write_array(st.pSpecializationInfo->pMapEntries, st.pSpecializationInfo->mapEntryCount);
                w.write_array(static_cast<const uint8_t*>(st.pSpecializationInfo->pData),
                              static_cast<uint32_t>(st.pSpecializationInfo->dataSize));
            }
        }

        w.write_u8(ci.pVertexInputState ? 1u : 0u);
        if (ci.pVertexInputState) {
            w.write_array(ci.pVertexInputState->pVertexBindingDescriptions,
                          ci.pVertexInputState->vertexBindingDescriptionCount);
            w.write_array(ci.pVertexInputState->pVertexAttributeDescriptions,
                          ci.pVertexInputState->vertexAttributeDescriptionCount);
        }

        w.write_u8(ci.pInputAssemblyState ? 1u : 0u);
        if (ci.pInputAssemblyState) {
            w.write_u32(static_cast<uint32_t>(ci.pInputAssemblyState->topology));
            w.write_u32(ci.pInputAssemblyState->primitiveRestartEnable);
        }

        w.write_u8(ci.pViewportState ? 1u : 0u);
        if (ci.pViewportState) {
            w.write_u32(ci.pViewportState->viewportCount);
            w.write_array(ci.pViewportState->pViewports,
                          ci.pViewportState->pViewports ? ci.pViewportState->viewportCount : 0u);
            w.write_u32(ci.pViewportState->scissorCount);
            w.write_array(ci.pViewportState->pScissors,
                          ci.pViewportState->pScissors ? ci.pViewportState->scissorCount : 0u);
        }

        w.write_u8(ci.pRasterizationState ? 1u : 0u);
        if (ci.pRasterizationState) {
            const auto& rs = *ci.pRasterizationState;
            w.write_u32(rs.depthClampEnable);
            w.write_u32(rs.rasterizerDiscardEnable);
            w.write_u32(static_cast<uint32_t>(rs.polygonMode));
            w.write_u32(rs.cullMode);
            w.write_u32(static_cast<uint32_t>(rs.frontFace));
            w.write_u32(rs.depthBiasEnable);
            w.write_f32(rs.depthBiasConstantFactor);
            w.write_f32(rs.depthBiasClamp);
            w.write_f32(rs.depthBiasSlopeFactor);
            w.write_f32(rs.lineWidth);
        }

        w.write_u8(ci.pMultisampleState ? 1u : 0u);
        if (ci.pMultisampleState) {
            const auto& ms = *ci.pMultisampleState;
            w.write_u32(static_cast<uint32_t>(ms.rasterizationSamples));
            w.write_u32(ms.sampleShadingEnable);
            w.write_f32(ms.minSampleShading);
            w.write_u32(ms.alphaToCoverageEnable);
            w.write_u32(ms.alphaToOneEnable);
        }

        w.write_u8(ci.pDepthStencilState ? 1u : 0u);
        if (ci.pDepthStencilState) {
            const auto& ds = *ci.pDepthStencilState;
            w.write_u32(ds.depthTestEnable);
            w.write_u32(ds.depthWriteEnable);
            w.write_u32(static_cast<uint32_t>(ds.depthCompareOp));
            w.write_u32(ds.depthBoundsTestEnable);
            w.write_u32(ds.stencilTestEnable);
            w.write_pod(ds.front);
            w.write_pod(ds.back);
            w.write_f32(ds.minDepthBounds);
            w.write_f32(ds.maxDepthBounds);
        }

        w.write_u8(ci.pColorBlendState ? 1u : 0u);
        if (ci.pColorBlendState) {
            const auto& cb = *ci.pColorBlendState;
            w.write_u32(cb.logicOpEnable);
            w.write_u32(static_cast<uint32_t>(cb.logicOp));
            w.write_array(cb.pAttachments, cb.attachmentCount);
            w.write_bytes(cb.blendConstants, sizeof(cb.blendConstants));
        }

        w.write_u8(ci.pDynamicState ? 1u : 0u);
        if (ci.pDynamicState) {
            w.write_array(ci.pDynamicState->pDynamicStates, ci.pDynamicState->dynamicStateCount);
        }

        w.write_u64(handle_id(ci.layout));
        w.write_u64(handle_id(ci.renderPass));
        w.write_u32(ci.subpass);

        int32_t vkr = VK_ERROR_UNKNOWN;
        std::vector<uint8_t> reply;
        if (!dev->instance->channel.call_sync(VGPU_VK_OP_CREATE_GRAPHICS_PIPELINE, w, vkr, reply) || vkr != VK_SUCCESS) {
            delete h;
            return static_cast<VkResult>(vkr);
        }
        pPipes[idx] = to_handle<VkPipeline>(h);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateComputePipelines(
    VkDevice device, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo* pInfos,
    const VkAllocationCallbacks*, VkPipeline* pPipes) {
    auto* dev = from_handle<VgpuDevice>(device);
    for (uint32_t idx = 0; idx < count; ++idx) {
        const auto& ci = pInfos[idx];
        auto* h = new VgpuHandle{alloc_id()};
        ByteWriter w;
        w.write_u64(dev->id);
        w.write_u64(h->id);
        w.write_u32(ci.flags);
        w.write_u64(handle_id(ci.stage.module));
        w.write_string(ci.stage.pName);
        w.write_u64(handle_id(ci.layout));
        int32_t vkr = VK_ERROR_UNKNOWN;
        std::vector<uint8_t> reply;
        if (!dev->instance->channel.call_sync(VGPU_VK_OP_CREATE_COMPUTE_PIPELINE, w, vkr, reply) || vkr != VK_SUCCESS) {
            delete h;
            return static_cast<VkResult>(vkr);
        }
        pPipes[idx] = to_handle<VkPipeline>(h);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyPipeline(VkDevice device, VkPipeline pipe, const VkAllocationCallbacks*) {
    if (!pipe) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(pipe);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_PIPELINE, w);
    delete h;
}

/* ============================================================================
 * Fences & Semaphores
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateFence(
    VkDevice device, const VkFenceCreateInfo* pInfo, const VkAllocationCallbacks*, VkFence* pFence) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    w.write_u32(pInfo->flags);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_FENCE, w);
    *pFence = to_handle<VkFence>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks*) {
    if (!fence) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(fence);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_FENCE, w);
    delete h;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_ResetFences(VkDevice device, uint32_t count, const VkFence* pFences) {
    auto* dev = from_handle<VgpuDevice>(device);
    std::vector<uint64_t> ids;
    for (uint32_t i = 0; i < count; ++i) ids.push_back(handle_id(pFences[i]));
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_array(ids.data(), static_cast<uint32_t>(ids.size()));
    dev->instance->channel.call_async(VGPU_VK_OP_RESET_FENCES, w);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetFenceStatus(VkDevice device, VkFence fence) {
    auto* dev = from_handle<VgpuDevice>(device);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(handle_id(fence));
    int32_t vkr = VK_NOT_READY;
    std::vector<uint8_t> reply;
    dev->instance->channel.call_sync(VGPU_VK_OP_GET_FENCE_STATUS, w, vkr, reply);
    return static_cast<VkResult>(vkr);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_WaitForFences(
    VkDevice device, uint32_t count, const VkFence* pFences, VkBool32 waitAll, uint64_t timeout) {
    auto* dev = from_handle<VgpuDevice>(device);
    std::vector<uint64_t> ids;
    for (uint32_t i = 0; i < count; ++i) ids.push_back(handle_id(pFences[i]));
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_array(ids.data(), static_cast<uint32_t>(ids.size()));
    w.write_u32(waitAll);
    w.write_u64(timeout);
    int32_t vkr = VK_SUCCESS;
    std::vector<uint8_t> reply;
    dev->instance->channel.call_sync(VGPU_VK_OP_WAIT_FOR_FENCES, w, vkr, reply);
    std::atomic_thread_fence(std::memory_order_acquire);
    return static_cast<VkResult>(vkr);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateSemaphore(
    VkDevice device, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* pSem) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = new VgpuHandle{alloc_id()};
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_CREATE_SEMAPHORE, w);
    *pSem = to_handle<VkSemaphore>(h);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroySemaphore(VkDevice device, VkSemaphore sem, const VkAllocationCallbacks*) {
    if (!sem) return;
    auto* dev = from_handle<VgpuDevice>(device);
    auto* h = from_handle<VgpuHandle>(sem);
    ByteWriter w;
    w.write_u64(dev->id);
    w.write_u64(h->id);
    dev->instance->channel.call_async(VGPU_VK_OP_DESTROY_SEMAPHORE, w);
    delete h;
}

/* ============================================================================
 * Command Pools, Command Buffers & Recording
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateCommandPool(
    VkDevice, const VkCommandPoolCreateInfo* pInfo, const VkAllocationCallbacks*, VkCommandPool* pPool) {
    auto* cp = new VgpuCommandPool{alloc_id(), pInfo->queueFamilyIndex};
    *pPool = to_handle<VkCommandPool>(cp);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyCommandPool(VkDevice, VkCommandPool pool, const VkAllocationCallbacks*) {
    if (pool) delete from_handle<VgpuCommandPool>(pool);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_ResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_AllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pInfo, VkCommandBuffer* pCmds) {
    auto* dev = from_handle<VgpuDevice>(device);
    for (uint32_t i = 0; i < pInfo->commandBufferCount; ++i) {
        auto* cb = new VgpuCommandBuffer();
        set_loader_magic_value(cb);
        cb->device = dev;
        cb->id = alloc_id();
        cb->level = pInfo->level;
        pCmds[i] = to_handle<VkCommandBuffer>(cb);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_FreeCommandBuffers(
    VkDevice device, VkCommandPool, uint32_t count, const VkCommandBuffer* pCmds) {
    auto* dev = from_handle<VgpuDevice>(device);
    for (uint32_t i = 0; i < count; ++i) {
        if (!pCmds[i]) continue;
        auto* cb = from_handle<VgpuCommandBuffer>(pCmds[i]);
        if (cb->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
            ByteWriter w;
            w.write_u64(dev->id);
            w.write_u64(cb->id);
            dev->instance->channel.call_async(VGPU_VK_OP_FREE_CMD_BUFFER, w);
        }
        delete cb;
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_TrimCommandPool(VkDevice, VkCommandPool, VkCommandPoolTrimFlags) {}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_ResetCommandBuffer(VkCommandBuffer cmd, VkCommandBufferResetFlags) {
    auto* cb = from_handle<VgpuCommandBuffer>(cmd);
    cb->stream.clear();
    cb->recorded = false;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* pInfo) {
    auto* cb = from_handle<VgpuCommandBuffer>(cmd);
    cb->stream.clear();
    cb->usage_flags = pInfo ? pInfo->flags : 0;
    cb->recorded = false;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_EndCommandBuffer(VkCommandBuffer cmd) {
    auto* cb = from_handle<VgpuCommandBuffer>(cmd);
    cb->recorded = true;
    if (cb->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
        /* Secondary command buffers are inlined directly on vkCmdExecuteCommands */
        return VK_SUCCESS;
    }
    ByteWriter w(cb->stream.size() + 32);
    w.write_u64(cb->device->id);
    w.write_u64(cb->id);
    w.write_u32(cb->usage_flags);
    w.write_u32(static_cast<uint32_t>(cb->stream.size()));
    w.write_bytes(cb->stream.data().data(), cb->stream.size());
    cb->device->instance->channel.call_async(VGPU_VK_OP_RECORD_CMD_BUFFER, w);
    return VK_SUCCESS;
}

/* vkCmd* recorders (zero RPC during recording; flushed in one batch on EndCommandBuffer) */

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBeginRenderPass(
    VkCommandBuffer cmd, const VkRenderPassBeginInfo* pInfo, VkSubpassContents) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_BEGIN_RENDER_PASS);
    s.write_u64(handle_id(pInfo->renderPass));
    s.write_u64(handle_id(pInfo->framebuffer));
    s.write_pod(pInfo->renderArea);
    s.write_array(pInfo->pClearValues, pInfo->clearValueCount);
    /* Secondary command buffers are inlined on the guest, so Host always executes inline */
    s.write_u32(static_cast<uint32_t>(VK_SUBPASS_CONTENTS_INLINE));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdNextSubpass(VkCommandBuffer cmd, VkSubpassContents) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_NEXT_SUBPASS);
    s.write_u32(static_cast<uint32_t>(VK_SUBPASS_CONTENTS_INLINE));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdExecuteCommands(
    VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer* pSecondaryCmds) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    for (uint32_t i = 0; i < count; ++i) {
        if (!pSecondaryCmds[i]) continue;
        auto* scb = from_handle<VgpuCommandBuffer>(pSecondaryCmds[i]);
        if (!scb->stream.data().empty()) {
            s.write_bytes(scb->stream.data().data(), scb->stream.size());
        }
    }
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdEndRenderPass(VkCommandBuffer cmd) {
    from_handle<VgpuCommandBuffer>(cmd)->stream.write_u32(VGPU_VK_CMD_END_RENDER_PASS);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipeline pipe) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_BIND_PIPELINE);
    s.write_u32(static_cast<uint32_t>(bp));
    s.write_u64(handle_id(pipe));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkViewport* vps) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_VIEWPORT);
    s.write_u32(first);
    s.write_array(vps, count);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D* scs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_SCISSOR);
    s.write_u32(first);
    s.write_array(scs, count);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetLineWidth(VkCommandBuffer cmd, float w) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_LINE_WIDTH);
    s.write_f32(w);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetDepthBias(VkCommandBuffer cmd, float c, float cl, float sl) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_DEPTH_BIAS);
    s.write_f32(c); s.write_f32(cl); s.write_f32(sl);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetBlendConstants(VkCommandBuffer cmd, const float bc[4]) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_BLEND_CONSTANTS);
    s.write_bytes(bc, 4 * sizeof(float));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetDepthBounds(VkCommandBuffer cmd, float mn, float mx) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_DEPTH_BOUNDS);
    s.write_f32(mn); s.write_f32(mx);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetStencilCompareMask(VkCommandBuffer cmd, VkStencilFaceFlags fm, uint32_t m) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_STENCIL_COMPARE_MASK);
    s.write_u32(fm); s.write_u32(m);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetStencilWriteMask(VkCommandBuffer cmd, VkStencilFaceFlags fm, uint32_t m) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_STENCIL_WRITE_MASK);
    s.write_u32(fm); s.write_u32(m);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetStencilReference(VkCommandBuffer cmd, VkStencilFaceFlags fm, uint32_t ref) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_SET_STENCIL_REFERENCE);
    s.write_u32(fm); s.write_u32(ref);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBindDescriptorSets(
    VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t firstSet,
    uint32_t setCount, const VkDescriptorSet* pSets, uint32_t dynCount, const uint32_t* pDynOffsets) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    std::vector<uint64_t> ids;
    for (uint32_t i = 0; i < setCount; ++i) ids.push_back(handle_id(pSets[i]));
    s.write_u32(VGPU_VK_CMD_BIND_DESCRIPTOR_SETS);
    s.write_u32(static_cast<uint32_t>(bp));
    s.write_u64(handle_id(layout));
    s.write_u32(firstSet);
    s.write_array(ids.data(), static_cast<uint32_t>(ids.size()));
    s.write_array(pDynOffsets, dynCount);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBindIndexBuffer(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkIndexType itype) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_BIND_INDEX_BUFFER);
    s.write_u64(buf_id(buffer));
    s.write_u64(offset);
    s.write_u32(static_cast<uint32_t>(itype));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBindVertexBuffers(
    VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkBuffer* pBufs, const VkDeviceSize* pOffs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    std::vector<uint64_t> ids;
    for (uint32_t i = 0; i < count; ++i) ids.push_back(buf_id(pBufs[i]));
    s.write_u32(VGPU_VK_CMD_BIND_VERTEX_BUFFERS);
    s.write_u32(first);
    s.write_array(ids.data(), static_cast<uint32_t>(ids.size()));
    s.write_array(pOffs, count);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdPushConstants(
    VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* vals) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_PUSH_CONSTANTS);
    s.write_u64(handle_id(layout));
    s.write_u32(stages);
    s.write_u32(offset);
    s.write_array(static_cast<const uint8_t*>(vals), size);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDraw(VkCommandBuffer cmd, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DRAW);
    s.write_u32(vc); s.write_u32(ic); s.write_u32(fv); s.write_u32(fi);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDrawIndexed(
    VkCommandBuffer cmd, uint32_t idxc, uint32_t ic, uint32_t fidx, int32_t vo, uint32_t fi) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DRAW_INDEXED);
    s.write_u32(idxc); s.write_u32(ic); s.write_u32(fidx); s.write_i32(vo); s.write_u32(fi);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDrawIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off, uint32_t cnt, uint32_t stride) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DRAW_INDIRECT);
    s.write_u64(buf_id(b)); s.write_u64(off); s.write_u32(cnt); s.write_u32(stride);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDrawIndexedIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off, uint32_t cnt, uint32_t stride) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DRAW_INDEXED_INDIRECT);
    s.write_u64(buf_id(b)); s.write_u64(off); s.write_u32(cnt); s.write_u32(stride);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DISPATCH);
    s.write_u32(x); s.write_u32(y); s.write_u32(z);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDispatchIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_DISPATCH_INDIRECT);
    s.write_u64(buf_id(b)); s.write_u64(off);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t cnt, const VkBufferCopy* regs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_COPY_BUFFER);
    s.write_u64(buf_id(src)); s.write_u64(buf_id(dst));
    s.write_array(regs, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdCopyImage(
    VkCommandBuffer cmd, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t cnt, const VkImageCopy* regs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_COPY_IMAGE);
    s.write_u64(img_id(src)); s.write_u32(static_cast<uint32_t>(sl));
    s.write_u64(img_id(dst)); s.write_u32(static_cast<uint32_t>(dl));
    s.write_array(regs, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBlitImage(
    VkCommandBuffer cmd, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl,
    uint32_t cnt, const VkImageBlit* regs, VkFilter filt) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_BLIT_IMAGE);
    s.write_u64(img_id(src)); s.write_u32(static_cast<uint32_t>(sl));
    s.write_u64(img_id(dst)); s.write_u32(static_cast<uint32_t>(dl));
    s.write_array(regs, cnt);
    s.write_u32(static_cast<uint32_t>(filt));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdCopyBufferToImage(
    VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout dl, uint32_t cnt, const VkBufferImageCopy* regs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_COPY_BUFFER_TO_IMAGE);
    s.write_u64(buf_id(src)); s.write_u64(img_id(dst)); s.write_u32(static_cast<uint32_t>(dl));
    s.write_array(regs, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdCopyImageToBuffer(
    VkCommandBuffer cmd, VkImage src, VkImageLayout sl, VkBuffer dst, uint32_t cnt, const VkBufferImageCopy* regs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_COPY_IMAGE_TO_BUFFER);
    s.write_u64(img_id(src)); s.write_u32(static_cast<uint32_t>(sl)); s.write_u64(buf_id(dst));
    s.write_array(regs, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdResolveImage(
    VkCommandBuffer cmd, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t cnt, const VkImageResolve* regs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_RESOLVE_IMAGE);
    s.write_u64(img_id(src)); s.write_u32(static_cast<uint32_t>(sl));
    s.write_u64(img_id(dst)); s.write_u32(static_cast<uint32_t>(dl));
    s.write_array(regs, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdUpdateBuffer(
    VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, const void* data) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_UPDATE_BUFFER);
    s.write_u64(buf_id(dst)); s.write_u64(off);
    s.write_array(static_cast<const uint8_t*>(data), static_cast<uint32_t>(sz));
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdFillBuffer(
    VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_FILL_BUFFER);
    s.write_u64(buf_id(dst)); s.write_u64(off); s.write_u64(sz); s.write_u32(data);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdClearColorImage(
    VkCommandBuffer cmd, VkImage img, VkImageLayout layout, const VkClearColorValue* cv,
    uint32_t cnt, const VkImageSubresourceRange* ranges) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_CLEAR_COLOR_IMAGE);
    s.write_u64(img_id(img)); s.write_u32(static_cast<uint32_t>(layout));
    s.write_pod(*cv);
    s.write_array(ranges, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdClearDepthStencilImage(
    VkCommandBuffer cmd, VkImage img, VkImageLayout layout, const VkClearDepthStencilValue* ds,
    uint32_t cnt, const VkImageSubresourceRange* ranges) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE);
    s.write_u64(img_id(img)); s.write_u32(static_cast<uint32_t>(layout));
    s.write_pod(*ds);
    s.write_array(ranges, cnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdClearAttachments(
    VkCommandBuffer cmd, uint32_t attCnt, const VkClearAttachment* atts, uint32_t rectCnt, const VkClearRect* rects) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_CLEAR_ATTACHMENTS);
    s.write_array(atts, attCnt);
    s.write_array(rects, rectCnt);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdPipelineBarrier(
    VkCommandBuffer cmd, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, VkDependencyFlags dep,
    uint32_t mbCnt, const VkMemoryBarrier* mbs,
    uint32_t bbCnt, const VkBufferMemoryBarrier* bbs,
    uint32_t ibCnt, const VkImageMemoryBarrier* ibs) {
    auto& s = from_handle<VgpuCommandBuffer>(cmd)->stream;
    s.write_u32(VGPU_VK_CMD_PIPELINE_BARRIER);
    s.write_u32(srcStage); s.write_u32(dstStage); s.write_u32(dep);

    s.write_u32(mbCnt);
    for (uint32_t i = 0; i < mbCnt; ++i) {
        s.write_u32(mbs[i].srcAccessMask);
        s.write_u32(mbs[i].dstAccessMask);
    }
    s.write_u32(bbCnt);
    for (uint32_t i = 0; i < bbCnt; ++i) {
        s.write_u32(bbs[i].srcAccessMask);
        s.write_u32(bbs[i].dstAccessMask);
        s.write_u32(bbs[i].srcQueueFamilyIndex);
        s.write_u32(bbs[i].dstQueueFamilyIndex);
        s.write_u64(buf_id(bbs[i].buffer));
        s.write_u64(bbs[i].offset);
        s.write_u64(bbs[i].size);
    }
    s.write_u32(ibCnt);
    for (uint32_t i = 0; i < ibCnt; ++i) {
        s.write_u32(ibs[i].srcAccessMask);
        s.write_u32(ibs[i].dstAccessMask);
        s.write_u32(static_cast<uint32_t>(ibs[i].oldLayout));
        s.write_u32(static_cast<uint32_t>(ibs[i].newLayout));
        s.write_u32(ibs[i].srcQueueFamilyIndex);
        s.write_u32(ibs[i].dstQueueFamilyIndex);
        s.write_u64(img_id(ibs[i].image));
        s.write_pod(ibs[i].subresourceRange);
    }
}

/* ============================================================================
 * Additional Vulkan 1.0 / 1.1 / 1.2 Core Entrypoints (for ANGLE / Skia)
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateRenderPass2(
    VkDevice device, const VkRenderPassCreateInfo2* pInfo, const VkAllocationCallbacks* pAlloc, VkRenderPass* pRP) {
    std::vector<VkAttachmentDescription> atts(pInfo->attachmentCount);
    for (uint32_t i = 0; i < pInfo->attachmentCount; ++i) {
        const auto& a = pInfo->pAttachments[i];
        atts[i] = {
            a.flags, a.format, a.samples,
            a.loadOp, a.storeOp, a.stencilLoadOp, a.stencilStoreOp,
            a.initialLayout, a.finalLayout
        };
    }

    struct SubpassStore {
        std::vector<VkAttachmentReference> inputs, colors, resolves;
        bool has_depth = false;
        VkAttachmentReference depth{};
    };
    std::vector<SubpassStore> store(pInfo->subpassCount);
    std::vector<VkSubpassDescription> sps(pInfo->subpassCount);
    for (uint32_t i = 0; i < pInfo->subpassCount; ++i) {
        const auto& sp = pInfo->pSubpasses[i];
        auto& st = store[i];
        st.inputs.resize(sp.inputAttachmentCount);
        for (uint32_t j = 0; j < sp.inputAttachmentCount; ++j)
            st.inputs[j] = { sp.pInputAttachments[j].attachment, sp.pInputAttachments[j].layout };
        st.colors.resize(sp.colorAttachmentCount);
        for (uint32_t j = 0; j < sp.colorAttachmentCount; ++j)
            st.colors[j] = { sp.pColorAttachments[j].attachment, sp.pColorAttachments[j].layout };
        if (sp.pResolveAttachments) {
            st.resolves.resize(sp.colorAttachmentCount);
            for (uint32_t j = 0; j < sp.colorAttachmentCount; ++j)
                st.resolves[j] = { sp.pResolveAttachments[j].attachment, sp.pResolveAttachments[j].layout };
        }
        if (sp.pDepthStencilAttachment) {
            st.has_depth = true;
            st.depth = { sp.pDepthStencilAttachment->attachment, sp.pDepthStencilAttachment->layout };
        }
        sps[i] = {};
        sps[i].flags = sp.flags;
        sps[i].pipelineBindPoint = sp.pipelineBindPoint;
        sps[i].inputAttachmentCount = sp.inputAttachmentCount;
        sps[i].pInputAttachments = st.inputs.empty() ? nullptr : st.inputs.data();
        sps[i].colorAttachmentCount = sp.colorAttachmentCount;
        sps[i].pColorAttachments = st.colors.empty() ? nullptr : st.colors.data();
        sps[i].pResolveAttachments = st.resolves.empty() ? nullptr : st.resolves.data();
        sps[i].pDepthStencilAttachment = st.has_depth ? &st.depth : nullptr;
        sps[i].preserveAttachmentCount = sp.preserveAttachmentCount;
        sps[i].pPreserveAttachments = sp.pPreserveAttachments;
    }

    std::vector<VkSubpassDependency> deps(pInfo->dependencyCount);
    for (uint32_t i = 0; i < pInfo->dependencyCount; ++i) {
        const auto& d = pInfo->pDependencies[i];
        deps[i] = {
            d.srcSubpass, d.dstSubpass, d.srcStageMask, d.dstStageMask,
            d.srcAccessMask, d.dstAccessMask, d.dependencyFlags
        };
    }

    VkRenderPassCreateInfo rp1{};
    rp1.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp1.flags = pInfo->flags;
    rp1.attachmentCount = static_cast<uint32_t>(atts.size());
    rp1.pAttachments = atts.data();
    rp1.subpassCount = static_cast<uint32_t>(sps.size());
    rp1.pSubpasses = sps.data();
    rp1.dependencyCount = static_cast<uint32_t>(deps.size());
    rp1.pDependencies = deps.data();
    return vgpu_CreateRenderPass(device, &rp1, pAlloc, pRP);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdBeginRenderPass2(
    VkCommandBuffer cmd, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo) {
    vgpu_CmdBeginRenderPass(cmd, pRenderPassBegin,
                            pSubpassBeginInfo ? pSubpassBeginInfo->contents : VK_SUBPASS_CONTENTS_INLINE);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdNextSubpass2(
    VkCommandBuffer cmd, const VkSubpassBeginInfo* pSubpassBeginInfo, const VkSubpassEndInfo*) {
    vgpu_CmdNextSubpass(cmd, pSubpassBeginInfo ? pSubpassBeginInfo->contents : VK_SUBPASS_CONTENTS_INLINE);
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdEndRenderPass2(VkCommandBuffer cmd, const VkSubpassEndInfo*) {
    vgpu_CmdEndRenderPass(cmd);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_MergePipelineCaches(VkDevice, VkPipelineCache, uint32_t, const VkPipelineCache*) {
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetRenderAreaGranularity(VkDevice, VkRenderPass, VkExtent2D* pGranularity) {
    if (pGranularity) *pGranularity = { 1, 1 };
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetDeviceMemoryCommitment(VkDevice, VkDeviceMemory, VkDeviceSize* pCommitted) {
    if (pCommitted) *pCommitted = 0;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetImageSparseMemoryRequirements(
    VkDevice, VkImage, uint32_t* pCount, VkSparseImageMemoryRequirements*) {
    if (pCount) *pCount = 0;
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetImageSparseMemoryRequirements2(
    VkDevice, const VkImageSparseMemoryRequirementsInfo2*, uint32_t* pCount, VkSparseImageMemoryRequirements2*) {
    if (pCount) *pCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_QueueBindSparse(VkQueue, uint32_t, const VkBindSparseInfo*, VkFence) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateBufferView(
    VkDevice, const VkBufferViewCreateInfo*, const VkAllocationCallbacks*, VkBufferView* pView) {
    *pView = to_handle<VkBufferView>(new VgpuHandle{alloc_id()});
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyBufferView(VkDevice, VkBufferView view, const VkAllocationCallbacks*) {
    if (view) delete from_handle<VgpuHandle>(view);
}

struct VgpuEvent {
    uint64_t id = 0;
    bool signaled = false;
};

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateEvent(
    VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* pEvent) {
    *pEvent = to_handle<VkEvent>(new VgpuEvent{alloc_id(), false});
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyEvent(VkDevice, VkEvent event, const VkAllocationCallbacks*) {
    if (event) delete from_handle<VgpuEvent>(event);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetEventStatus(VkDevice, VkEvent event) {
    return from_handle<VgpuEvent>(event)->signaled ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_SetEvent(VkDevice, VkEvent event) {
    from_handle<VgpuEvent>(event)->signaled = true;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_ResetEvent(VkDevice, VkEvent event) {
    from_handle<VgpuEvent>(event)->signaled = false;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdResetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdWaitEvents(
    VkCommandBuffer cmd, uint32_t, const VkEvent*,
    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
    uint32_t mbCnt, const VkMemoryBarrier* mbs,
    uint32_t bbCnt, const VkBufferMemoryBarrier* bbs,
    uint32_t ibCnt, const VkImageMemoryBarrier* ibs) {
    vgpu_CmdPipelineBarrier(cmd, srcStage, dstStage, 0, mbCnt, mbs, bbCnt, bbs, ibCnt, ibs);
}

struct VgpuQueryPool {
    uint64_t id = 0;
    VkQueryType type = VK_QUERY_TYPE_OCCLUSION;
    uint32_t count = 0;
};

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateQueryPool(
    VkDevice, const VkQueryPoolCreateInfo* pInfo, const VkAllocationCallbacks*, VkQueryPool* pPool) {
    *pPool = to_handle<VkQueryPool>(new VgpuQueryPool{alloc_id(), pInfo->queryType, pInfo->queryCount});
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyQueryPool(VkDevice, VkQueryPool pool, const VkAllocationCallbacks*) {
    if (pool) delete from_handle<VgpuQueryPool>(pool);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetQueryPoolResults(
    VkDevice, VkQueryPool, uint32_t, uint32_t queryCount, size_t dataSize,
    void* pData, VkDeviceSize stride, VkQueryResultFlags flags) {
    if (pData && dataSize > 0) {
        std::memset(pData, 0, dataSize);
        if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) {
            bool is64 = (flags & VK_QUERY_RESULT_64_BIT) != 0;
            size_t elem = is64 ? 8 : 4;
            size_t step = stride ? static_cast<size_t>(stride) : elem * 2;
            auto* base = static_cast<uint8_t*>(pData);
            for (uint32_t i = 0; i < queryCount; ++i) {
                if (i * step + elem * 2 <= dataSize) {
                    if (is64) { uint64_t avail = 1; std::memcpy(base + i * step + 8, &avail, 8); }
                    else { uint32_t avail = 1; std::memcpy(base + i * step + 4, &avail, 4); }
                }
            }
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_ResetQueryPool(VkDevice, VkQueryPool, uint32_t, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdBeginQuery(VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdEndQuery(VkCommandBuffer, VkQueryPool, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdResetQueryPool(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdWriteTimestamp(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL vgpu_CmdCopyQueryPoolResults(
    VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdSetDeviceMask(VkCommandBuffer, uint32_t) {}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDispatchBase(
    VkCommandBuffer cmd, uint32_t, uint32_t, uint32_t, uint32_t x, uint32_t y, uint32_t z) {
    vgpu_CmdDispatch(cmd, x, y, z);
}

VKAPI_ATTR void VKAPI_CALL vgpu_GetDeviceGroupPeerMemoryFeatures(
    VkDevice, uint32_t, uint32_t, uint32_t, VkPeerMemoryFeatureFlags* pFeatures) {
    if (pFeatures) *pFeatures = 0;
}

struct VgpuDescriptorUpdateTemplate {
    uint64_t id = 0;
    std::vector<VkDescriptorUpdateTemplateEntry> entries;
};

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateDescriptorUpdateTemplate(
    VkDevice, const VkDescriptorUpdateTemplateCreateInfo* pInfo, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* pTemplate) {
    auto* t = new VgpuDescriptorUpdateTemplate();
    t->id = alloc_id();
    if (pInfo && pInfo->pDescriptorUpdateEntries && pInfo->descriptorUpdateEntryCount > 0) {
        t->entries.assign(pInfo->pDescriptorUpdateEntries,
                          pInfo->pDescriptorUpdateEntries + pInfo->descriptorUpdateEntryCount);
    }
    *pTemplate = to_handle<VkDescriptorUpdateTemplate>(t);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroyDescriptorUpdateTemplate(
    VkDevice, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks*) {
    if (tmpl) delete from_handle<VgpuDescriptorUpdateTemplate>(tmpl);
}

VKAPI_ATTR void VKAPI_CALL vgpu_UpdateDescriptorSetWithTemplate(
    VkDevice device, VkDescriptorSet dstSet, VkDescriptorUpdateTemplate tmpl, const void* pData) {
    if (!tmpl || !pData) return;
    auto* t = from_handle<VgpuDescriptorUpdateTemplate>(tmpl);
    const auto* base = static_cast<const uint8_t*>(pData);
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<std::vector<VkDescriptorImageInfo>> imgs(t->entries.size());
    std::vector<std::vector<VkDescriptorBufferInfo>> bufs(t->entries.size());
    for (size_t i = 0; i < t->entries.size(); ++i) {
        const auto& e = t->entries[i];
        VkWriteDescriptorSet wr{};
        wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr.dstSet = dstSet;
        wr.dstBinding = e.dstBinding;
        wr.dstArrayElement = e.dstArrayElement;
        wr.descriptorCount = e.descriptorCount;
        wr.descriptorType = e.descriptorType;
        if (e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
            e.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
            e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
            e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
            e.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            imgs[i].resize(e.descriptorCount);
            for (uint32_t j = 0; j < e.descriptorCount; ++j) {
                std::memcpy(&imgs[i][j], base + e.offset + j * e.stride, sizeof(VkDescriptorImageInfo));
            }
            wr.pImageInfo = imgs[i].data();
            writes.push_back(wr);
        } else if (e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                   e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                   e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                   e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            bufs[i].resize(e.descriptorCount);
            for (uint32_t j = 0; j < e.descriptorCount; ++j) {
                std::memcpy(&bufs[i][j], base + e.offset + j * e.stride, sizeof(VkDescriptorBufferInfo));
            }
            wr.pBufferInfo = bufs[i].data();
            writes.push_back(wr);
        }
    }
    if (!writes.empty()) {
        vgpu_UpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateSamplerYcbcrConversion(
    VkDevice, const VkSamplerYcbcrConversionCreateInfo*, const VkAllocationCallbacks*,
    VkSamplerYcbcrConversion* pConv) {
    *pConv = to_handle<VkSamplerYcbcrConversion>(new VgpuHandle{alloc_id()});
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroySamplerYcbcrConversion(
    VkDevice, VkSamplerYcbcrConversion conv, const VkAllocationCallbacks*) {
    if (conv) delete from_handle<VgpuHandle>(conv);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetSemaphoreCounterValue(VkDevice, VkSemaphore, uint64_t* pValue) {
    if (pValue) *pValue = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_WaitSemaphores(VkDevice, const VkSemaphoreWaitInfo*, uint64_t) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_SignalSemaphore(VkDevice, const VkSemaphoreSignalInfo*) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkDeviceAddress VKAPI_CALL vgpu_GetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo*) {
    return 0;
}

VKAPI_ATTR uint64_t VKAPI_CALL vgpu_GetBufferOpaqueCaptureAddress(VkDevice, const VkBufferDeviceAddressInfo*) {
    return 0;
}

VKAPI_ATTR uint64_t VKAPI_CALL vgpu_GetDeviceMemoryOpaqueCaptureAddress(
    VkDevice, const VkDeviceMemoryOpaqueCaptureAddressInfo*) {
    return 0;
}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDrawIndirectCount(
    VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {}

VKAPI_ATTR void VKAPI_CALL vgpu_CmdDrawIndexedIndirectCount(
    VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    /* Release barrier guarantees all mapped nvdimm writes are visible to Host GPU */
    std::atomic_thread_fence(std::memory_order_release);

    auto* q = from_handle<VgpuQueue>(queue);
    ByteWriter w;
    w.write_u64(q->device->id);
    w.write_u32(submitCount);
    w.write_u64(handle_id(fence));
    for (uint32_t i = 0; i < submitCount; ++i) {
        const auto& si = pSubmits[i];
        std::vector<uint64_t> wids, cids, sids;
        for (uint32_t j = 0; j < si.waitSemaphoreCount; ++j) wids.push_back(handle_id(si.pWaitSemaphores[j]));
        for (uint32_t j = 0; j < si.commandBufferCount; ++j) cids.push_back(from_handle<VgpuCommandBuffer>(si.pCommandBuffers[j])->id);
        for (uint32_t j = 0; j < si.signalSemaphoreCount; ++j) sids.push_back(handle_id(si.pSignalSemaphores[j]));
        w.write_array(wids.data(), static_cast<uint32_t>(wids.size()));
        w.write_array(si.pWaitDstStageMask, si.waitSemaphoreCount);
        w.write_array(cids.data(), static_cast<uint32_t>(cids.size()));
        w.write_array(sids.data(), static_cast<uint32_t>(sids.size()));
    }
    q->device->instance->channel.call_async(VGPU_VK_OP_QUEUE_SUBMIT, w);
    return VK_SUCCESS;
}

/* ============================================================================
 * Wayland WSI (VK_KHR_surface + VK_KHR_wayland_surface + VK_KHR_swapchain)
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateWaylandSurfaceKHR(
    VkInstance, const VkWaylandSurfaceCreateInfoKHR* pInfo, const VkAllocationCallbacks*, VkSurfaceKHR* pSurface) {
    auto* surf = new VgpuWaylandSurface();
    surf->display = pInfo->display;
    surf->surface = pInfo->surface;
    surf->queue = wl_display_create_queue(surf->display);
    surf->wrapped_display = static_cast<wl_display*>(wl_proxy_create_wrapper(surf->display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(surf->wrapped_display), surf->queue);
    surf->registry = wl_display_get_registry(surf->wrapped_display);
    wl_registry_add_listener(surf->registry, &kWsiRegistryListener, surf);
    wl_display_roundtrip_queue(surf->display, surf->queue);

    if (!surf->dmabuf) {
        std::cerr << "[vgpu-icd] WARNING: Wayland compositor did not advertise zwp_linux_dmabuf_v1\n";
    }
    *pSurface = to_handle<VkSurfaceKHR>(surf);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*) {
    if (!surface) return;
    auto* surf = from_handle<VgpuWaylandSurface>(surface);
    if (surf->dmabuf) zwp_linux_dmabuf_v1_destroy(surf->dmabuf);
    if (surf->registry) wl_registry_destroy(surf->registry);
    if (surf->wrapped_display) wl_proxy_wrapper_destroy(surf->wrapped_display);
    if (surf->queue) wl_event_queue_destroy(surf->queue);
    delete surf;
}

VKAPI_ATTR VkBool32 VKAPI_CALL vgpu_GetPhysicalDeviceWaylandPresentationSupportKHR(
    VkPhysicalDevice, uint32_t, struct wl_display*) {
    return VK_TRUE;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* pSupported) {
    *pSupported = VK_TRUE;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* pCaps) {
    pCaps->minImageCount = 2;
    pCaps->maxImageCount = 8;
    pCaps->currentExtent = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    pCaps->minImageExtent = { 1, 1 };
    pCaps->maxImageExtent = { 8192, 8192 };
    pCaps->maxImageArrayLayers = 1;
    pCaps->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pCaps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pCaps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    pCaps->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                 VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* pFormats) {
    static const VkSurfaceFormatKHR kFormats[] = {
        { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_B8G8R8A8_SRGB,  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
    };
    uint32_t total = static_cast<uint32_t>(sizeof(kFormats) / sizeof(kFormats[0]));
    if (!pFormats) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    std::memcpy(pFormats, kFormats, n * sizeof(VkSurfaceFormatKHR));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkPresentModeKHR* pModes) {
    static const VkPresentModeKHR kModes[] = {
        VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_MAILBOX_KHR,
        VK_PRESENT_MODE_IMMEDIATE_KHR,
    };
    uint32_t total = static_cast<uint32_t>(sizeof(kModes) / sizeof(kModes[0]));
    if (!pModes) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    std::memcpy(pModes, kModes, n * sizeof(VkPresentModeKHR));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pInfo, const VkAllocationCallbacks*, VkSwapchainKHR* pSwapchain) {
    auto* dev = from_handle<VgpuDevice>(device);
    auto* surf = from_handle<VgpuWaylandSurface>(pInfo->surface);
    if (!surf || !surf->dmabuf) return VK_ERROR_SURFACE_LOST_KHR;

    auto* sc = new VgpuSwapchain();
    sc->device = dev;
    sc->surface = surf;
    sc->width = std::max(1u, pInfo->imageExtent.width);
    sc->height = std::max(1u, pInfo->imageExtent.height);
    sc->format = pInfo->imageFormat;
    sc->present_mode = pInfo->presentMode;

    uint32_t count = std::max(pInfo->minImageCount, 2u);
    bool opaque = (pInfo->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
    uint32_t drm_fourcc = vk_format_to_drm_fourcc(sc->format, opaque);
    sc->slots.resize(count);

    for (uint32_t i = 0; i < count; ++i) {
        auto& slot = sc->slots[i];
        int dmabuf_fd = -1;
        if (!dev->instance->channel.alloc_host_gpu_bo(sc->width, sc->height, drm_fourcc, slot.bo, dmabuf_fd)) {
            delete sc;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }

        /* Create real Host Vulkan VkImage exported as zero-copy id<MTLTexture> */
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = sc->format;
        ici.extent = { sc->width, sc->height, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = pInfo->imageArrayLayers ? pInfo->imageArrayLayers : 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = pInfo->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = pInfo->imageSharingMode;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkResult r = create_image_internal(dev, &ici, slot.bo.host_resource_id, &slot.image);
        if (r != VK_SUCCESS) {
            ::close(dmabuf_fd);
            dev->instance->channel.free_host_gpu_bo(slot.bo);
            delete sc;
            return r;
        }

        /* Export real Linux dma-buf FD into Wayland via zwp_linux_dmabuf_v1 */
        auto* params = zwp_linux_dmabuf_v1_create_params(surf->dmabuf);
        zwp_linux_buffer_params_v1_add(params, dmabuf_fd, 0, 0, slot.bo.stride, 0, 0);
        slot.wl_buf = zwp_linux_buffer_params_v1_create_immed(
            params, static_cast<int32_t>(sc->width), static_cast<int32_t>(sc->height), drm_fourcc, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        ::close(dmabuf_fd);

        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(slot.wl_buf), surf->queue);
        wl_buffer_add_listener(slot.wl_buf, &kWsiBufferListener, &slot);
    }

    wl_display_flush(surf->display);
    *pSwapchain = to_handle<VkSwapchainKHR>(sc);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vgpu_DestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks*) {
    if (!swapchain) return;
    auto* sc = from_handle<VgpuSwapchain>(swapchain);
    if (sc->frame_cb) {
        wl_callback_destroy(sc->frame_cb);
        sc->frame_cb = nullptr;
    }
    for (auto& slot : sc->slots) {
        if (slot.wl_buf) wl_buffer_destroy(slot.wl_buf);
        if (slot.image) vgpu_DestroyImage(device, to_handle<VkImage>(slot.image), nullptr);
        sc->device->instance->channel.free_host_gpu_bo(slot.bo);
    }
    if (sc->surface) wl_display_flush(sc->surface->display);
    delete sc;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_GetSwapchainImagesKHR(
    VkDevice, VkSwapchainKHR swapchain, uint32_t* pCount, VkImage* pImages) {
    auto* sc = from_handle<VgpuSwapchain>(swapchain);
    uint32_t total = static_cast<uint32_t>(sc->slots.size());
    if (!pImages) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    for (uint32_t i = 0; i < n; ++i) pImages[i] = to_handle<VkImage>(sc->slots[i].image);
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_AcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t, VkSemaphore semaphore, VkFence fence, uint32_t* pIndex) {
    auto* sc = from_handle<VgpuSwapchain>(swapchain);
    wl_display_dispatch_queue_pending(sc->surface->display, sc->surface->queue);

    /* Pace FIFO presentation smoothly to display refresh via Wayland frame callback */
    if (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR) {
        int guard = 0;
        while (sc->frame_pending && guard++ < 4) {
            if (wl_display_dispatch_queue(sc->surface->display, sc->surface->queue) < 0) break;
        }
    }

    uint32_t chosen = sc->next_idx % static_cast<uint32_t>(sc->slots.size());
    for (uint32_t i = 0; i < sc->slots.size(); ++i) {
        uint32_t cand = (sc->next_idx + i) % static_cast<uint32_t>(sc->slots.size());
        if (!sc->slots[cand].busy) {
            chosen = cand;
            break;
        }
    }
    sc->next_idx = (chosen + 1) % static_cast<uint32_t>(sc->slots.size());
    *pIndex = chosen;

    /* Signal acquire semaphore / fence on Host Vulkan queue so subsequent vkQueueSubmit doesn't block */
    if (semaphore != VK_NULL_HANDLE || fence != VK_NULL_HANDLE) {
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (semaphore != VK_NULL_HANDLE) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &semaphore;
        }
        auto* dev = from_handle<VgpuDevice>(device);
        vgpu_QueueSubmit(to_handle<VkQueue>(&dev->queue), 1, &si, fence);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_AcquireNextImage2KHR(
    VkDevice dev, const VkAcquireNextImageInfoKHR* pInfo, uint32_t* pIndex) {
    return vgpu_AcquireNextImageKHR(dev, pInfo->swapchain, pInfo->timeout, pInfo->semaphore, pInfo->fence, pIndex);
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    auto* q = from_handle<VgpuQueue>(queue);
    std::vector<uint64_t> wait_ids;
    for (uint32_t i = 0; i < pPresentInfo->waitSemaphoreCount; ++i) {
        wait_ids.push_back(handle_id(pPresentInfo->pWaitSemaphores[i]));
    }

    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
        auto* sc = from_handle<VgpuSwapchain>(pPresentInfo->pSwapchains[i]);
        uint32_t idx = pPresentInfo->pImageIndices[i];
        if (idx >= sc->slots.size()) return VK_ERROR_OUT_OF_DATE_KHR;
        auto& slot = sc->slots[idx];

        /* 1. Sync Host Vulkan queue & attach GPU fence to host_resource_id */
        ByteWriter w;
        w.write_u64(q->device->id);
        w.write_u64(slot.image->id);
        w.write_u64(slot.bo.host_resource_id);
        w.write_array(wait_ids.data(), static_cast<uint32_t>(wait_ids.size()));
        int32_t vkr = VK_SUCCESS;
        std::vector<uint8_t> reply;
        q->device->instance->channel.call_sync(VGPU_VK_OP_PREPARE_PRESENT, w, vkr, reply);

        /* 2. Commit zero-copy dma-buf wl_buffer to Wayland surface */
        slot.busy = true;
        auto* wrapped_surf = static_cast<wl_surface*>(wl_proxy_create_wrapper(sc->surface->surface));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapped_surf), sc->surface->queue);

        wl_surface_attach(wrapped_surf, slot.wl_buf, 0, 0);
        wl_surface_damage_buffer(wrapped_surf, 0, 0,
                                 static_cast<int32_t>(sc->width),
                                 static_cast<int32_t>(sc->height));
        if (!sc->frame_pending) {
            sc->frame_cb = wl_surface_frame(wrapped_surf);
            wl_callback_add_listener(sc->frame_cb, &kWsiFrameListener, sc);
            sc->frame_pending = true;
        }
        wl_surface_commit(wrapped_surf);
        wl_proxy_wrapper_destroy(wrapped_surf);
        wl_display_flush(sc->surface->display);

        if (pPresentInfo->pResults) pPresentInfo->pResults[i] = VK_SUCCESS;
    }
    return VK_SUCCESS;
}

/* ============================================================================
 * Proc Address Dispatch Table
 * ============================================================================ */

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vgpu_GetDeviceProcAddr(VkDevice, const char* pName);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vgpu_GetInstanceProcAddr(VkInstance, const char* pName);

struct ProcEntry {
    const char* name;
    PFN_vkVoidFunction fn;
};

#define VK_ENTRY(name) { "vk" #name, reinterpret_cast<PFN_vkVoidFunction>(vgpu_##name) }

static const ProcEntry kProcTable[] = {
    VK_ENTRY(GetInstanceProcAddr),
    VK_ENTRY(GetDeviceProcAddr),
    VK_ENTRY(EnumerateInstanceVersion),
    VK_ENTRY(EnumerateInstanceExtensionProperties),
    VK_ENTRY(EnumerateInstanceLayerProperties),
    VK_ENTRY(CreateInstance),
    VK_ENTRY(DestroyInstance),
    VK_ENTRY(EnumeratePhysicalDevices),
    VK_ENTRY(GetPhysicalDeviceProperties),
    VK_ENTRY(GetPhysicalDeviceProperties2),
    { "vkGetPhysicalDeviceProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceProperties2) },
    VK_ENTRY(GetPhysicalDeviceFeatures),
    VK_ENTRY(GetPhysicalDeviceFeatures2),
    { "vkGetPhysicalDeviceFeatures2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceFeatures2) },
    VK_ENTRY(GetPhysicalDeviceMemoryProperties),
    VK_ENTRY(GetPhysicalDeviceMemoryProperties2),
    { "vkGetPhysicalDeviceMemoryProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceMemoryProperties2) },
    VK_ENTRY(GetPhysicalDeviceQueueFamilyProperties),
    VK_ENTRY(GetPhysicalDeviceQueueFamilyProperties2),
    { "vkGetPhysicalDeviceQueueFamilyProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceQueueFamilyProperties2) },
    VK_ENTRY(GetPhysicalDeviceFormatProperties),
    VK_ENTRY(GetPhysicalDeviceFormatProperties2),
    { "vkGetPhysicalDeviceFormatProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceFormatProperties2) },
    VK_ENTRY(GetPhysicalDeviceImageFormatProperties),
    VK_ENTRY(GetPhysicalDeviceImageFormatProperties2),
    { "vkGetPhysicalDeviceImageFormatProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceImageFormatProperties2) },
    VK_ENTRY(GetPhysicalDeviceSparseImageFormatProperties),
    VK_ENTRY(GetPhysicalDeviceSparseImageFormatProperties2),
    { "vkGetPhysicalDeviceSparseImageFormatProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceSparseImageFormatProperties2) },
    VK_ENTRY(GetPhysicalDeviceExternalBufferProperties),
    { "vkGetPhysicalDeviceExternalBufferPropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceExternalBufferProperties) },
    VK_ENTRY(GetPhysicalDeviceExternalSemaphoreProperties),
    { "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceExternalSemaphoreProperties) },
    VK_ENTRY(GetPhysicalDeviceExternalFenceProperties),
    { "vkGetPhysicalDeviceExternalFencePropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetPhysicalDeviceExternalFenceProperties) },
    VK_ENTRY(EnumeratePhysicalDeviceGroups),
    { "vkEnumeratePhysicalDeviceGroupsKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_EnumeratePhysicalDeviceGroups) },
    VK_ENTRY(EnumerateDeviceExtensionProperties),
    VK_ENTRY(EnumerateDeviceLayerProperties),

    VK_ENTRY(CreateDevice),
    VK_ENTRY(DestroyDevice),
    VK_ENTRY(GetDeviceQueue),
    VK_ENTRY(GetDeviceQueue2),
    VK_ENTRY(DeviceWaitIdle),
    VK_ENTRY(QueueWaitIdle),
    VK_ENTRY(QueueSubmit),

    VK_ENTRY(AllocateMemory),
    VK_ENTRY(FreeMemory),
    VK_ENTRY(MapMemory),
    VK_ENTRY(UnmapMemory),
    VK_ENTRY(FlushMappedMemoryRanges),
    VK_ENTRY(InvalidateMappedMemoryRanges),
    VK_ENTRY(CreateBuffer),
    VK_ENTRY(DestroyBuffer),
    VK_ENTRY(GetBufferMemoryRequirements),
    VK_ENTRY(GetBufferMemoryRequirements2),
    { "vkGetBufferMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetBufferMemoryRequirements2) },
    VK_ENTRY(BindBufferMemory),
    VK_ENTRY(BindBufferMemory2),
    { "vkBindBufferMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_BindBufferMemory2) },
    VK_ENTRY(CreateImage),
    VK_ENTRY(DestroyImage),
    VK_ENTRY(GetImageMemoryRequirements),
    VK_ENTRY(GetImageMemoryRequirements2),
    { "vkGetImageMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetImageMemoryRequirements2) },
    VK_ENTRY(BindImageMemory),
    VK_ENTRY(BindImageMemory2),
    { "vkBindImageMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_BindImageMemory2) },
    VK_ENTRY(GetImageSubresourceLayout),
    VK_ENTRY(CreateImageView),
    VK_ENTRY(DestroyImageView),
    VK_ENTRY(CreateSampler),
    VK_ENTRY(DestroySampler),

    VK_ENTRY(CreateShaderModule),
    VK_ENTRY(DestroyShaderModule),
    VK_ENTRY(CreateRenderPass),
    VK_ENTRY(DestroyRenderPass),
    VK_ENTRY(CreateFramebuffer),
    VK_ENTRY(DestroyFramebuffer),
    VK_ENTRY(CreateDescriptorSetLayout),
    VK_ENTRY(DestroyDescriptorSetLayout),
    VK_ENTRY(GetDescriptorSetLayoutSupport),
    { "vkGetDescriptorSetLayoutSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetDescriptorSetLayoutSupport) },
    VK_ENTRY(CreateDescriptorPool),
    VK_ENTRY(DestroyDescriptorPool),
    VK_ENTRY(ResetDescriptorPool),
    VK_ENTRY(AllocateDescriptorSets),
    VK_ENTRY(FreeDescriptorSets),
    VK_ENTRY(UpdateDescriptorSets),
    VK_ENTRY(CreatePipelineLayout),
    VK_ENTRY(DestroyPipelineLayout),
    VK_ENTRY(CreatePipelineCache),
    VK_ENTRY(DestroyPipelineCache),
    VK_ENTRY(GetPipelineCacheData),
    VK_ENTRY(CreateGraphicsPipelines),
    VK_ENTRY(CreateComputePipelines),
    VK_ENTRY(DestroyPipeline),

    VK_ENTRY(CreateFence),
    VK_ENTRY(DestroyFence),
    VK_ENTRY(ResetFences),
    VK_ENTRY(GetFenceStatus),
    VK_ENTRY(WaitForFences),
    VK_ENTRY(CreateSemaphore),
    VK_ENTRY(DestroySemaphore),

    VK_ENTRY(CreateCommandPool),
    VK_ENTRY(DestroyCommandPool),
    VK_ENTRY(ResetCommandPool),
    VK_ENTRY(TrimCommandPool),
    { "vkTrimCommandPoolKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_TrimCommandPool) },
    VK_ENTRY(AllocateCommandBuffers),
    VK_ENTRY(FreeCommandBuffers),
    VK_ENTRY(ResetCommandBuffer),
    VK_ENTRY(BeginCommandBuffer),
    VK_ENTRY(EndCommandBuffer),

    VK_ENTRY(CmdBeginRenderPass),
    VK_ENTRY(CmdNextSubpass),
    VK_ENTRY(CmdEndRenderPass),
    VK_ENTRY(CmdExecuteCommands),
    VK_ENTRY(CmdBindPipeline),
    VK_ENTRY(CmdSetViewport),
    VK_ENTRY(CmdSetScissor),
    VK_ENTRY(CmdSetLineWidth),
    VK_ENTRY(CmdSetDepthBias),
    VK_ENTRY(CmdSetBlendConstants),
    VK_ENTRY(CmdSetDepthBounds),
    VK_ENTRY(CmdSetStencilCompareMask),
    VK_ENTRY(CmdSetStencilWriteMask),
    VK_ENTRY(CmdSetStencilReference),
    VK_ENTRY(CmdBindDescriptorSets),
    VK_ENTRY(CmdBindIndexBuffer),
    VK_ENTRY(CmdBindVertexBuffers),
    VK_ENTRY(CmdPushConstants),
    VK_ENTRY(CmdDraw),
    VK_ENTRY(CmdDrawIndexed),
    VK_ENTRY(CmdDrawIndirect),
    VK_ENTRY(CmdDrawIndexedIndirect),
    VK_ENTRY(CmdDispatch),
    VK_ENTRY(CmdDispatchIndirect),
    VK_ENTRY(CmdCopyBuffer),
    VK_ENTRY(CmdCopyImage),
    VK_ENTRY(CmdBlitImage),
    VK_ENTRY(CmdCopyBufferToImage),
    VK_ENTRY(CmdCopyImageToBuffer),
    VK_ENTRY(CmdResolveImage),
    VK_ENTRY(CmdUpdateBuffer),
    VK_ENTRY(CmdFillBuffer),
    VK_ENTRY(CmdClearColorImage),
    VK_ENTRY(CmdClearDepthStencilImage),
    VK_ENTRY(CmdClearAttachments),
    VK_ENTRY(CmdPipelineBarrier),

    VK_ENTRY(CreateRenderPass2),
    { "vkCreateRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CreateRenderPass2) },
    VK_ENTRY(CmdBeginRenderPass2),
    { "vkCmdBeginRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdBeginRenderPass2) },
    VK_ENTRY(CmdNextSubpass2),
    { "vkCmdNextSubpass2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdNextSubpass2) },
    VK_ENTRY(CmdEndRenderPass2),
    { "vkCmdEndRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdEndRenderPass2) },
    VK_ENTRY(MergePipelineCaches),
    VK_ENTRY(GetRenderAreaGranularity),
    VK_ENTRY(GetDeviceMemoryCommitment),
    VK_ENTRY(GetImageSparseMemoryRequirements),
    VK_ENTRY(GetImageSparseMemoryRequirements2),
    { "vkGetImageSparseMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetImageSparseMemoryRequirements2) },
    VK_ENTRY(QueueBindSparse),
    VK_ENTRY(CreateBufferView),
    VK_ENTRY(DestroyBufferView),
    VK_ENTRY(CreateEvent),
    VK_ENTRY(DestroyEvent),
    VK_ENTRY(GetEventStatus),
    VK_ENTRY(SetEvent),
    VK_ENTRY(ResetEvent),
    VK_ENTRY(CmdSetEvent),
    VK_ENTRY(CmdResetEvent),
    VK_ENTRY(CmdWaitEvents),
    VK_ENTRY(CreateQueryPool),
    VK_ENTRY(DestroyQueryPool),
    VK_ENTRY(GetQueryPoolResults),
    VK_ENTRY(ResetQueryPool),
    { "vkResetQueryPoolEXT", reinterpret_cast<PFN_vkVoidFunction>(vgpu_ResetQueryPool) },
    VK_ENTRY(CmdBeginQuery),
    VK_ENTRY(CmdEndQuery),
    VK_ENTRY(CmdResetQueryPool),
    VK_ENTRY(CmdWriteTimestamp),
    VK_ENTRY(CmdCopyQueryPoolResults),
    VK_ENTRY(CmdSetDeviceMask),
    { "vkCmdSetDeviceMaskKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdSetDeviceMask) },
    VK_ENTRY(CmdDispatchBase),
    { "vkCmdDispatchBaseKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdDispatchBase) },
    VK_ENTRY(GetDeviceGroupPeerMemoryFeatures),
    { "vkGetDeviceGroupPeerMemoryFeaturesKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetDeviceGroupPeerMemoryFeatures) },
    VK_ENTRY(CreateDescriptorUpdateTemplate),
    { "vkCreateDescriptorUpdateTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CreateDescriptorUpdateTemplate) },
    VK_ENTRY(DestroyDescriptorUpdateTemplate),
    { "vkDestroyDescriptorUpdateTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_DestroyDescriptorUpdateTemplate) },
    VK_ENTRY(UpdateDescriptorSetWithTemplate),
    { "vkUpdateDescriptorSetWithTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_UpdateDescriptorSetWithTemplate) },
    VK_ENTRY(CreateSamplerYcbcrConversion),
    { "vkCreateSamplerYcbcrConversionKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CreateSamplerYcbcrConversion) },
    VK_ENTRY(DestroySamplerYcbcrConversion),
    { "vkDestroySamplerYcbcrConversionKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_DestroySamplerYcbcrConversion) },
    VK_ENTRY(GetSemaphoreCounterValue),
    { "vkGetSemaphoreCounterValueKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetSemaphoreCounterValue) },
    VK_ENTRY(WaitSemaphores),
    { "vkWaitSemaphoresKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_WaitSemaphores) },
    VK_ENTRY(SignalSemaphore),
    { "vkSignalSemaphoreKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_SignalSemaphore) },
    VK_ENTRY(GetBufferDeviceAddress),
    { "vkGetBufferDeviceAddressKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetBufferDeviceAddress) },
    VK_ENTRY(GetBufferOpaqueCaptureAddress),
    { "vkGetBufferOpaqueCaptureAddressKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetBufferOpaqueCaptureAddress) },
    VK_ENTRY(GetDeviceMemoryOpaqueCaptureAddress),
    { "vkGetDeviceMemoryOpaqueCaptureAddressKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_GetDeviceMemoryOpaqueCaptureAddress) },
    VK_ENTRY(CmdDrawIndirectCount),
    { "vkCmdDrawIndirectCountKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdDrawIndirectCount) },
    VK_ENTRY(CmdDrawIndexedIndirectCount),
    { "vkCmdDrawIndexedIndirectCountKHR", reinterpret_cast<PFN_vkVoidFunction>(vgpu_CmdDrawIndexedIndirectCount) },

    VK_ENTRY(CreateWaylandSurfaceKHR),
    VK_ENTRY(DestroySurfaceKHR),
    VK_ENTRY(GetPhysicalDeviceWaylandPresentationSupportKHR),
    VK_ENTRY(GetPhysicalDeviceSurfaceSupportKHR),
    VK_ENTRY(GetPhysicalDeviceSurfaceCapabilitiesKHR),
    VK_ENTRY(GetPhysicalDeviceSurfaceFormatsKHR),
    VK_ENTRY(GetPhysicalDeviceSurfacePresentModesKHR),
    VK_ENTRY(CreateSwapchainKHR),
    VK_ENTRY(DestroySwapchainKHR),
    VK_ENTRY(GetSwapchainImagesKHR),
    VK_ENTRY(AcquireNextImageKHR),
    VK_ENTRY(AcquireNextImage2KHR),
    VK_ENTRY(QueuePresentKHR),
};

static PFN_vkVoidFunction lookup_proc(const char* pName) {
    if (!pName) return nullptr;
    for (const auto& e : kProcTable) {
        if (std::strcmp(e.name, pName) == 0) return e.fn;
    }
    static bool debug = (std::getenv("VGPU_ICD_DEBUG") != nullptr);
    if (debug) {
        std::cerr << "[vgpu-icd] missing proc: " << pName << "\n";
    }
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vgpu_GetDeviceProcAddr(VkDevice, const char* pName) {
    return lookup_proc(pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vgpu_GetInstanceProcAddr(VkInstance, const char* pName) {
    return lookup_proc(pName);
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* pSupportedVersion) {
    if (!pSupportedVersion) return VK_ERROR_INITIALIZATION_FAILED;
    if (*pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* pName) {
    return vgpu_GetInstanceProcAddr(instance, pName);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance, const char* pName) {
    return lookup_proc(pName);
}

} // extern "C"
