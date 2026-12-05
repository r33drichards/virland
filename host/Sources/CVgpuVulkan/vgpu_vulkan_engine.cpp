#include "vgpu_vulkan_engine.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_metal.h>

#include "../../../common/protocol.h"
#include "../../../common/vk_protocol.h"
#include "../../../common/vk_stream.hpp"

using vgpu::ByteReader;
using vgpu::ByteWriter;

namespace {

static uint32_t vk_format_to_drm_fourcc(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return VGPU_FORMAT_XRGB8888;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return VGPU_FORMAT_XBGR8888;
        default:
            return VGPU_FORMAT_XRGB8888;
    }
}

struct VkInstFns {
    PFN_vkGetInstanceProcAddr                        getInstanceProcAddr = nullptr;
    PFN_vkCreateInstance                             createInstance = nullptr;
    PFN_vkDestroyInstance                            destroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices                   enumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties                getPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures                  getPhysicalDeviceFeatures = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties          getPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties     getPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties          getPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties     getPhysicalDeviceImageFormatProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties         enumerateDeviceExtensionProperties = nullptr;
    PFN_vkCreateDevice                               createDevice = nullptr;
    PFN_vkGetDeviceProcAddr                          getDeviceProcAddr = nullptr;
};

struct VkDevFns {
    PFN_vkDestroyDevice                    destroyDevice = nullptr;
    PFN_vkDeviceWaitIdle                   deviceWaitIdle = nullptr;
    PFN_vkGetDeviceQueue                   getDeviceQueue = nullptr;
    PFN_vkQueueSubmit                      queueSubmit = nullptr;
    PFN_vkQueueWaitIdle                    queueWaitIdle = nullptr;

    PFN_vkAllocateMemory                   allocateMemory = nullptr;
    PFN_vkFreeMemory                       freeMemory = nullptr;
    PFN_vkCreateBuffer                     createBuffer = nullptr;
    PFN_vkDestroyBuffer                    destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements      getBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory                 bindBufferMemory = nullptr;

    PFN_vkCreateImage                      createImage = nullptr;
    PFN_vkDestroyImage                     destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements       getImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory                  bindImageMemory = nullptr;
    PFN_vkGetImageSubresourceLayout        getImageSubresourceLayout = nullptr;
    PFN_vkCreateImageView                  createImageView = nullptr;
    PFN_vkDestroyImageView                 destroyImageView = nullptr;
    PFN_vkCreateSampler                    createSampler = nullptr;
    PFN_vkDestroySampler                   destroySampler = nullptr;

    PFN_vkCreateShaderModule               createShaderModule = nullptr;
    PFN_vkDestroyShaderModule              destroyShaderModule = nullptr;
    PFN_vkCreateRenderPass                 createRenderPass = nullptr;
    PFN_vkDestroyRenderPass                destroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer                createFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer               destroyFramebuffer = nullptr;
    PFN_vkCreateDescriptorSetLayout        createDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout       destroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool             createDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool            destroyDescriptorPool = nullptr;
    PFN_vkResetDescriptorPool              resetDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets           allocateDescriptorSets = nullptr;
    PFN_vkFreeDescriptorSets               freeDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets             updateDescriptorSets = nullptr;
    PFN_vkCreatePipelineLayout             createPipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout            destroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines          createGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines           createComputePipelines = nullptr;
    PFN_vkDestroyPipeline                  destroyPipeline = nullptr;

    PFN_vkCreateFence                      createFence = nullptr;
    PFN_vkDestroyFence                     destroyFence = nullptr;
    PFN_vkResetFences                      resetFences = nullptr;
    PFN_vkGetFenceStatus                   getFenceStatus = nullptr;
    PFN_vkWaitForFences                    waitForFences = nullptr;
    PFN_vkCreateSemaphore                  createSemaphore = nullptr;
    PFN_vkDestroySemaphore                 destroySemaphore = nullptr;

    PFN_vkCreateCommandPool                createCommandPool = nullptr;
    PFN_vkDestroyCommandPool               destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers           allocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers               freeCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer               resetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer               beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer                 endCommandBuffer = nullptr;

    PFN_vkCmdBeginRenderPass               cmdBeginRenderPass = nullptr;
    PFN_vkCmdNextSubpass                   cmdNextSubpass = nullptr;
    PFN_vkCmdEndRenderPass                 cmdEndRenderPass = nullptr;
    PFN_vkCmdBindPipeline                  cmdBindPipeline = nullptr;
    PFN_vkCmdSetViewport                   cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor                    cmdSetScissor = nullptr;
    PFN_vkCmdSetLineWidth                  cmdSetLineWidth = nullptr;
    PFN_vkCmdSetDepthBias                  cmdSetDepthBias = nullptr;
    PFN_vkCmdSetBlendConstants             cmdSetBlendConstants = nullptr;
    PFN_vkCmdSetDepthBounds                cmdSetDepthBounds = nullptr;
    PFN_vkCmdSetStencilCompareMask         cmdSetStencilCompareMask = nullptr;
    PFN_vkCmdSetStencilWriteMask           cmdSetStencilWriteMask = nullptr;
    PFN_vkCmdSetStencilReference           cmdSetStencilReference = nullptr;
    PFN_vkCmdBindDescriptorSets            cmdBindDescriptorSets = nullptr;
    PFN_vkCmdBindIndexBuffer               cmdBindIndexBuffer = nullptr;
    PFN_vkCmdBindVertexBuffers             cmdBindVertexBuffers = nullptr;
    PFN_vkCmdPushConstants                 cmdPushConstants = nullptr;
    PFN_vkCmdDraw                          cmdDraw = nullptr;
    PFN_vkCmdDrawIndexed                   cmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndirect                  cmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect           cmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDispatch                      cmdDispatch = nullptr;
    PFN_vkCmdDispatchIndirect              cmdDispatchIndirect = nullptr;
    PFN_vkCmdCopyBuffer                    cmdCopyBuffer = nullptr;
    PFN_vkCmdCopyImage                     cmdCopyImage = nullptr;
    PFN_vkCmdBlitImage                     cmdBlitImage = nullptr;
    PFN_vkCmdCopyBufferToImage             cmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer             cmdCopyImageToBuffer = nullptr;
    PFN_vkCmdResolveImage                  cmdResolveImage = nullptr;
    PFN_vkCmdUpdateBuffer                  cmdUpdateBuffer = nullptr;
    PFN_vkCmdFillBuffer                    cmdFillBuffer = nullptr;
    PFN_vkCmdClearColorImage               cmdClearColorImage = nullptr;
    PFN_vkCmdClearDepthStencilImage        cmdClearDepthStencilImage = nullptr;
    PFN_vkCmdClearAttachments              cmdClearAttachments = nullptr;
    PFN_vkCmdPipelineBarrier               cmdPipelineBarrier = nullptr;

    /* Extensions */
    PFN_vkGetMemoryHostPointerPropertiesEXT getMemoryHostPointerPropertiesEXT = nullptr;
    PFN_vkGetMemoryMetalHandleEXT           getMemoryMetalHandleEXT = nullptr;
    PFN_vkExportMetalObjectsEXT             exportMetalObjectsEXT = nullptr;
};

struct ImageEntry {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory dedicated_mem = VK_NULL_HANDLE;
    uint64_t host_resource_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t drm_format = 0;
};

struct HostDevice {
    VkDevice device = VK_NULL_HANDLE;
    VkDevFns fn{};
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkFence present_fence = VK_NULL_HANDLE;
    VkSemaphore present_timeline = VK_NULL_HANDLE;
    void* present_mtl_event = nullptr;
    uint64_t present_timeline_val = 0;
    uint32_t host_ptr_mem_type_bits = 0;

    std::unordered_map<uint64_t, VkDeviceMemory>        memories;
    std::unordered_map<uint64_t, VkBuffer>              buffers;
    std::unordered_map<uint64_t, ImageEntry>            images;
    std::unordered_map<uint64_t, VkImageView>           image_views;
    std::unordered_map<uint64_t, VkSampler>             samplers;
    std::unordered_map<uint64_t, VkShaderModule>        shader_modules;
    std::unordered_map<uint64_t, VkRenderPass>          render_passes;
    std::unordered_map<uint64_t, VkFramebuffer>         framebuffers;
    std::unordered_map<uint64_t, VkDescriptorSetLayout> desc_layouts;
    std::unordered_map<uint64_t, VkDescriptorPool>      desc_pools;
    std::unordered_map<uint64_t, VkDescriptorSet>       desc_sets;
    std::unordered_map<uint64_t, VkPipelineLayout>      pipe_layouts;
    std::unordered_map<uint64_t, VkPipeline>            pipelines;
    std::unordered_map<uint64_t, VkFence>               fences;
    std::unordered_map<uint64_t, VkSemaphore>           semaphores;
    std::unordered_map<uint64_t, VkCommandBuffer>       cmd_buffers;
};

struct ClientState {
    uint32_t id = 0;
    std::unordered_map<uint64_t, HostDevice> devices;
};

template <typename Fn>
static void load_dev_fn(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(gdpa(dev, name));
}

static void load_all_dev_fns(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, VkDevFns& f) {
    load_dev_fn(gdpa, dev, "vkDestroyDevice", f.destroyDevice);
    load_dev_fn(gdpa, dev, "vkDeviceWaitIdle", f.deviceWaitIdle);
    load_dev_fn(gdpa, dev, "vkGetDeviceQueue", f.getDeviceQueue);
    load_dev_fn(gdpa, dev, "vkQueueSubmit", f.queueSubmit);
    load_dev_fn(gdpa, dev, "vkQueueWaitIdle", f.queueWaitIdle);

    load_dev_fn(gdpa, dev, "vkAllocateMemory", f.allocateMemory);
    load_dev_fn(gdpa, dev, "vkFreeMemory", f.freeMemory);
    load_dev_fn(gdpa, dev, "vkCreateBuffer", f.createBuffer);
    load_dev_fn(gdpa, dev, "vkDestroyBuffer", f.destroyBuffer);
    load_dev_fn(gdpa, dev, "vkGetBufferMemoryRequirements", f.getBufferMemoryRequirements);
    load_dev_fn(gdpa, dev, "vkBindBufferMemory", f.bindBufferMemory);

    load_dev_fn(gdpa, dev, "vkCreateImage", f.createImage);
    load_dev_fn(gdpa, dev, "vkDestroyImage", f.destroyImage);
    load_dev_fn(gdpa, dev, "vkGetImageMemoryRequirements", f.getImageMemoryRequirements);
    load_dev_fn(gdpa, dev, "vkBindImageMemory", f.bindImageMemory);
    load_dev_fn(gdpa, dev, "vkGetImageSubresourceLayout", f.getImageSubresourceLayout);
    load_dev_fn(gdpa, dev, "vkCreateImageView", f.createImageView);
    load_dev_fn(gdpa, dev, "vkDestroyImageView", f.destroyImageView);
    load_dev_fn(gdpa, dev, "vkCreateSampler", f.createSampler);
    load_dev_fn(gdpa, dev, "vkDestroySampler", f.destroySampler);

    load_dev_fn(gdpa, dev, "vkCreateShaderModule", f.createShaderModule);
    load_dev_fn(gdpa, dev, "vkDestroyShaderModule", f.destroyShaderModule);
    load_dev_fn(gdpa, dev, "vkCreateRenderPass", f.createRenderPass);
    load_dev_fn(gdpa, dev, "vkDestroyRenderPass", f.destroyRenderPass);
    load_dev_fn(gdpa, dev, "vkCreateFramebuffer", f.createFramebuffer);
    load_dev_fn(gdpa, dev, "vkDestroyFramebuffer", f.destroyFramebuffer);
    load_dev_fn(gdpa, dev, "vkCreateDescriptorSetLayout", f.createDescriptorSetLayout);
    load_dev_fn(gdpa, dev, "vkDestroyDescriptorSetLayout", f.destroyDescriptorSetLayout);
    load_dev_fn(gdpa, dev, "vkCreateDescriptorPool", f.createDescriptorPool);
    load_dev_fn(gdpa, dev, "vkDestroyDescriptorPool", f.destroyDescriptorPool);
    load_dev_fn(gdpa, dev, "vkResetDescriptorPool", f.resetDescriptorPool);
    load_dev_fn(gdpa, dev, "vkAllocateDescriptorSets", f.allocateDescriptorSets);
    load_dev_fn(gdpa, dev, "vkFreeDescriptorSets", f.freeDescriptorSets);
    load_dev_fn(gdpa, dev, "vkUpdateDescriptorSets", f.updateDescriptorSets);
    load_dev_fn(gdpa, dev, "vkCreatePipelineLayout", f.createPipelineLayout);
    load_dev_fn(gdpa, dev, "vkDestroyPipelineLayout", f.destroyPipelineLayout);
    load_dev_fn(gdpa, dev, "vkCreateGraphicsPipelines", f.createGraphicsPipelines);
    load_dev_fn(gdpa, dev, "vkCreateComputePipelines", f.createComputePipelines);
    load_dev_fn(gdpa, dev, "vkDestroyPipeline", f.destroyPipeline);

    load_dev_fn(gdpa, dev, "vkCreateFence", f.createFence);
    load_dev_fn(gdpa, dev, "vkDestroyFence", f.destroyFence);
    load_dev_fn(gdpa, dev, "vkResetFences", f.resetFences);
    load_dev_fn(gdpa, dev, "vkGetFenceStatus", f.getFenceStatus);
    load_dev_fn(gdpa, dev, "vkWaitForFences", f.waitForFences);
    load_dev_fn(gdpa, dev, "vkCreateSemaphore", f.createSemaphore);
    load_dev_fn(gdpa, dev, "vkDestroySemaphore", f.destroySemaphore);

    load_dev_fn(gdpa, dev, "vkCreateCommandPool", f.createCommandPool);
    load_dev_fn(gdpa, dev, "vkDestroyCommandPool", f.destroyCommandPool);
    load_dev_fn(gdpa, dev, "vkAllocateCommandBuffers", f.allocateCommandBuffers);
    load_dev_fn(gdpa, dev, "vkFreeCommandBuffers", f.freeCommandBuffers);
    load_dev_fn(gdpa, dev, "vkResetCommandBuffer", f.resetCommandBuffer);
    load_dev_fn(gdpa, dev, "vkBeginCommandBuffer", f.beginCommandBuffer);
    load_dev_fn(gdpa, dev, "vkEndCommandBuffer", f.endCommandBuffer);

    load_dev_fn(gdpa, dev, "vkCmdBeginRenderPass", f.cmdBeginRenderPass);
    load_dev_fn(gdpa, dev, "vkCmdNextSubpass", f.cmdNextSubpass);
    load_dev_fn(gdpa, dev, "vkCmdEndRenderPass", f.cmdEndRenderPass);
    load_dev_fn(gdpa, dev, "vkCmdBindPipeline", f.cmdBindPipeline);
    load_dev_fn(gdpa, dev, "vkCmdSetViewport", f.cmdSetViewport);
    load_dev_fn(gdpa, dev, "vkCmdSetScissor", f.cmdSetScissor);
    load_dev_fn(gdpa, dev, "vkCmdSetLineWidth", f.cmdSetLineWidth);
    load_dev_fn(gdpa, dev, "vkCmdSetDepthBias", f.cmdSetDepthBias);
    load_dev_fn(gdpa, dev, "vkCmdSetBlendConstants", f.cmdSetBlendConstants);
    load_dev_fn(gdpa, dev, "vkCmdSetDepthBounds", f.cmdSetDepthBounds);
    load_dev_fn(gdpa, dev, "vkCmdSetStencilCompareMask", f.cmdSetStencilCompareMask);
    load_dev_fn(gdpa, dev, "vkCmdSetStencilWriteMask", f.cmdSetStencilWriteMask);
    load_dev_fn(gdpa, dev, "vkCmdSetStencilReference", f.cmdSetStencilReference);
    load_dev_fn(gdpa, dev, "vkCmdBindDescriptorSets", f.cmdBindDescriptorSets);
    load_dev_fn(gdpa, dev, "vkCmdBindIndexBuffer", f.cmdBindIndexBuffer);
    load_dev_fn(gdpa, dev, "vkCmdBindVertexBuffers", f.cmdBindVertexBuffers);
    load_dev_fn(gdpa, dev, "vkCmdPushConstants", f.cmdPushConstants);
    load_dev_fn(gdpa, dev, "vkCmdDraw", f.cmdDraw);
    load_dev_fn(gdpa, dev, "vkCmdDrawIndexed", f.cmdDrawIndexed);
    load_dev_fn(gdpa, dev, "vkCmdDrawIndirect", f.cmdDrawIndirect);
    load_dev_fn(gdpa, dev, "vkCmdDrawIndexedIndirect", f.cmdDrawIndexedIndirect);
    load_dev_fn(gdpa, dev, "vkCmdDispatch", f.cmdDispatch);
    load_dev_fn(gdpa, dev, "vkCmdDispatchIndirect", f.cmdDispatchIndirect);
    load_dev_fn(gdpa, dev, "vkCmdCopyBuffer", f.cmdCopyBuffer);
    load_dev_fn(gdpa, dev, "vkCmdCopyImage", f.cmdCopyImage);
    load_dev_fn(gdpa, dev, "vkCmdBlitImage", f.cmdBlitImage);
    load_dev_fn(gdpa, dev, "vkCmdCopyBufferToImage", f.cmdCopyBufferToImage);
    load_dev_fn(gdpa, dev, "vkCmdCopyImageToBuffer", f.cmdCopyImageToBuffer);
    load_dev_fn(gdpa, dev, "vkCmdResolveImage", f.cmdResolveImage);
    load_dev_fn(gdpa, dev, "vkCmdUpdateBuffer", f.cmdUpdateBuffer);
    load_dev_fn(gdpa, dev, "vkCmdFillBuffer", f.cmdFillBuffer);
    load_dev_fn(gdpa, dev, "vkCmdClearColorImage", f.cmdClearColorImage);
    load_dev_fn(gdpa, dev, "vkCmdClearDepthStencilImage", f.cmdClearDepthStencilImage);
    load_dev_fn(gdpa, dev, "vkCmdClearAttachments", f.cmdClearAttachments);
    load_dev_fn(gdpa, dev, "vkCmdPipelineBarrier", f.cmdPipelineBarrier);

    load_dev_fn(gdpa, dev, "vkGetMemoryHostPointerPropertiesEXT", f.getMemoryHostPointerPropertiesEXT);
    load_dev_fn(gdpa, dev, "vkGetMemoryMetalHandleEXT", f.getMemoryMetalHandleEXT);
    load_dev_fn(gdpa, dev, "vkExportMetalObjectsEXT", f.exportMetalObjectsEXT);
}

} // namespace

struct VgpuVkEngine {
    void* shm_base = nullptr;
    size_t shm_size = 0;
    vgpu_vk_engine_callbacks cbs{};
    bool verbose = false;

    void* icd_lib = nullptr;
    std::string backend_name;
    VkInstFns inst_fn{};
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys_dev = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties phys_props{};
    VkPhysicalDeviceFeatures phys_feats{};
    VkPhysicalDeviceMemoryProperties phys_mem_props{};
    std::vector<VkQueueFamilyProperties> queue_families;

    bool has_portability_subset = false;
    bool has_ext_host_memory = false;
    bool has_ext_metal_memory = false;
    bool has_ext_metal_objects = false;
    bool has_khr_external_memory = false;
    bool has_timeline_semaphore = false;
    uint32_t probe_host_ptr_mem_type_bits = 0;

    std::mutex mu;
    std::unordered_map<uint32_t, ClientState> clients;

    void destroy_host_device(HostDevice& hd) {
        if (hd.device == VK_NULL_HANDLE) return;
        if (hd.fn.deviceWaitIdle) hd.fn.deviceWaitIdle(hd.device);

        for (auto& kv : hd.images) {
            if (kv.second.host_resource_id != 0 && cbs.unregister_texture) {
                cbs.unregister_texture(cbs.ctx, kv.second.host_resource_id);
            }
            if (kv.second.image != VK_NULL_HANDLE)
                hd.fn.destroyImage(hd.device, kv.second.image, nullptr);
            if (kv.second.dedicated_mem != VK_NULL_HANDLE)
                hd.fn.freeMemory(hd.device, kv.second.dedicated_mem, nullptr);
        }
        hd.images.clear();

        for (auto& kv : hd.framebuffers) hd.fn.destroyFramebuffer(hd.device, kv.second, nullptr);
        for (auto& kv : hd.pipelines) hd.fn.destroyPipeline(hd.device, kv.second, nullptr);
        for (auto& kv : hd.pipe_layouts) hd.fn.destroyPipelineLayout(hd.device, kv.second, nullptr);
        for (auto& kv : hd.desc_pools) hd.fn.destroyDescriptorPool(hd.device, kv.second, nullptr);
        for (auto& kv : hd.desc_layouts) hd.fn.destroyDescriptorSetLayout(hd.device, kv.second, nullptr);
        for (auto& kv : hd.render_passes) hd.fn.destroyRenderPass(hd.device, kv.second, nullptr);
        for (auto& kv : hd.shader_modules) hd.fn.destroyShaderModule(hd.device, kv.second, nullptr);
        for (auto& kv : hd.samplers) hd.fn.destroySampler(hd.device, kv.second, nullptr);
        for (auto& kv : hd.image_views) hd.fn.destroyImageView(hd.device, kv.second, nullptr);
        for (auto& kv : hd.buffers) hd.fn.destroyBuffer(hd.device, kv.second, nullptr);
        for (auto& kv : hd.memories) hd.fn.freeMemory(hd.device, kv.second, nullptr);
        for (auto& kv : hd.fences) hd.fn.destroyFence(hd.device, kv.second, nullptr);
        for (auto& kv : hd.semaphores) hd.fn.destroySemaphore(hd.device, kv.second, nullptr);

        if (hd.present_timeline != VK_NULL_HANDLE)
            hd.fn.destroySemaphore(hd.device, hd.present_timeline, nullptr);
        if (hd.present_fence != VK_NULL_HANDLE)
            hd.fn.destroyFence(hd.device, hd.present_fence, nullptr);
        if (hd.cmd_pool != VK_NULL_HANDLE)
            hd.fn.destroyCommandPool(hd.device, hd.cmd_pool, nullptr);

        hd.fn.destroyDevice(hd.device, nullptr);
        hd.device = VK_NULL_HANDLE;
    }

    VkResult create_host_device(HostDevice& hd) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = 0;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        std::vector<const char*> exts;
        if (has_portability_subset) exts.push_back("VK_KHR_portability_subset");
        if (has_khr_external_memory) exts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
        if (has_ext_host_memory) exts.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
        if (has_ext_metal_memory) exts.push_back(VK_EXT_EXTERNAL_MEMORY_METAL_EXTENSION_NAME);
        if (has_ext_metal_objects) exts.push_back(VK_EXT_METAL_OBJECTS_EXTENSION_NAME);

        VkPhysicalDeviceVulkan12Features f12{};
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f12.timelineSemaphore = has_timeline_semaphore ? VK_TRUE : VK_FALSE;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = has_timeline_semaphore ? &f12 : nullptr;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        dci.ppEnabledExtensionNames = exts.data();
        dci.pEnabledFeatures = &phys_feats;

        VkResult r = inst_fn.createDevice(phys_dev, &dci, nullptr, &hd.device);
        if (r != VK_SUCCESS) {
            std::fprintf(stderr, "[vk] vkCreateDevice failed: %d\n", r);
            return r;
        }

        load_all_dev_fns(inst_fn.getDeviceProcAddr, hd.device, hd.fn);
        hd.fn.getDeviceQueue(hd.device, 0, 0, &hd.queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = 0;
        hd.fn.createCommandPool(hd.device, &cpci, nullptr, &hd.cmd_pool);

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        hd.fn.createFence(hd.device, &fci, nullptr, &hd.present_fence);

        if (has_ext_metal_objects && has_timeline_semaphore && hd.fn.exportMetalObjectsEXT) {
            VkExportMetalObjectCreateInfoEXT expEvt{};
            expEvt.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT;
            expEvt.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_SHARED_EVENT_BIT_EXT;

            VkSemaphoreTypeCreateInfo stci{};
            stci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            stci.pNext = &expEvt;
            stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            stci.initialValue = 0;

            VkSemaphoreCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            sci.pNext = &stci;
            if (hd.fn.createSemaphore(hd.device, &sci, nullptr, &hd.present_timeline) == VK_SUCCESS) {
                VkExportMetalSharedEventInfoEXT seInfo{};
                seInfo.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_SHARED_EVENT_INFO_EXT;
                seInfo.semaphore = hd.present_timeline;
                VkExportMetalObjectsInfoEXT eo{};
                eo.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT;
                eo.pNext = &seInfo;
                hd.fn.exportMetalObjectsEXT(hd.device, &eo);
                hd.present_mtl_event = seInfo.mtlSharedEvent;
            }
        }

        if (has_ext_host_memory && hd.fn.getMemoryHostPointerPropertiesEXT && shm_base) {
            void* pool_ptr = static_cast<uint8_t*>(shm_base) + VGPU_SHM_POOL_OFFSET;
            VkMemoryHostPointerPropertiesEXT hp{};
            hp.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
            if (hd.fn.getMemoryHostPointerPropertiesEXT(
                    hd.device,
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                    pool_ptr, &hp) == VK_SUCCESS) {
                hd.host_ptr_mem_type_bits = hp.memoryTypeBits;
            }
        }
        return VK_SUCCESS;
    }

    void send_reply(uint32_t client_id, uint32_t op, VkResult res, uint64_t seq, const ByteWriter& body) {
        if (!cbs.send_reply) return;
        vgpu_vk_reply_header rh{};
        rh.op = op;
        rh.vk_result = static_cast<int32_t>(res);
        rh.seq = seq;
        rh.data_len = static_cast<uint32_t>(body.size());

        std::vector<uint8_t> pkt(sizeof(rh) + body.size());
        std::memcpy(pkt.data(), &rh, sizeof(rh));
        if (body.size() > 0) {
            std::memcpy(pkt.data() + sizeof(rh), body.data().data(), body.size());
        }
        cbs.send_reply(cbs.ctx, client_id, pkt.data(), static_cast<uint32_t>(pkt.size()));
    }

    VkResult record_command_buffer(HostDevice& hd, uint64_t cmd_id,
                                   VkCommandBufferUsageFlags usage_flags,
                                   const uint8_t* stream_ptr, size_t stream_len) {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        auto it = hd.cmd_buffers.find(cmd_id);
        if (it == hd.cmd_buffers.end()) {
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = hd.cmd_pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkResult r = hd.fn.allocateCommandBuffers(hd.device, &ai, &cb);
            if (r != VK_SUCCESS) return r;
            hd.cmd_buffers[cmd_id] = cb;
        } else {
            cb = it->second;
            hd.fn.resetCommandBuffer(cb, 0);
        }

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = usage_flags;
        VkResult r = hd.fn.beginCommandBuffer(cb, &bi);
        if (r != VK_SUCCESS) return r;

        ByteReader cr(stream_ptr, stream_len);
        while (cr.remaining() >= 4 && cr.ok()) {
            uint32_t cop = cr.read_u32();
            switch (cop) {
                case VGPU_VK_CMD_BEGIN_RENDER_PASS: {
                    uint64_t rp_id = cr.read_u64();
                    uint64_t fb_id = cr.read_u64();
                    VkRect2D area{}; cr.read_pod(area);
                    auto clears = cr.read_array<VkClearValue>();
                    VkSubpassContents contents = static_cast<VkSubpassContents>(cr.read_u32());
                    VkRenderPassBeginInfo rpbi{};
                    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                    rpbi.renderPass = hd.render_passes[rp_id];
                    rpbi.framebuffer = hd.framebuffers[fb_id];
                    rpbi.renderArea = area;
                    rpbi.clearValueCount = static_cast<uint32_t>(clears.size());
                    rpbi.pClearValues = clears.data();
                    hd.fn.cmdBeginRenderPass(cb, &rpbi, contents);
                    break;
                }
                case VGPU_VK_CMD_NEXT_SUBPASS: {
                    VkSubpassContents contents = static_cast<VkSubpassContents>(cr.read_u32());
                    hd.fn.cmdNextSubpass(cb, contents);
                    break;
                }
                case VGPU_VK_CMD_END_RENDER_PASS:
                    hd.fn.cmdEndRenderPass(cb);
                    break;
                case VGPU_VK_CMD_BIND_PIPELINE: {
                    VkPipelineBindPoint bp = static_cast<VkPipelineBindPoint>(cr.read_u32());
                    uint64_t pipe_id = cr.read_u64();
                    hd.fn.cmdBindPipeline(cb, bp, hd.pipelines[pipe_id]);
                    break;
                }
                case VGPU_VK_CMD_SET_VIEWPORT: {
                    uint32_t first = cr.read_u32();
                    auto vps = cr.read_array<VkViewport>();
                    if (!vps.empty()) hd.fn.cmdSetViewport(cb, first, static_cast<uint32_t>(vps.size()), vps.data());
                    break;
                }
                case VGPU_VK_CMD_SET_SCISSOR: {
                    uint32_t first = cr.read_u32();
                    auto scs = cr.read_array<VkRect2D>();
                    if (!scs.empty()) hd.fn.cmdSetScissor(cb, first, static_cast<uint32_t>(scs.size()), scs.data());
                    break;
                }
                case VGPU_VK_CMD_SET_LINE_WIDTH:
                    hd.fn.cmdSetLineWidth(cb, cr.read_f32());
                    break;
                case VGPU_VK_CMD_SET_DEPTH_BIAS: {
                    float c = cr.read_f32(), cl = cr.read_f32(), s = cr.read_f32();
                    hd.fn.cmdSetDepthBias(cb, c, cl, s);
                    break;
                }
                case VGPU_VK_CMD_SET_BLEND_CONSTANTS: {
                    float bc[4]; cr.read_bytes(bc, sizeof(bc));
                    hd.fn.cmdSetBlendConstants(cb, bc);
                    break;
                }
                case VGPU_VK_CMD_SET_DEPTH_BOUNDS: {
                    float mn = cr.read_f32(), mx = cr.read_f32();
                    hd.fn.cmdSetDepthBounds(cb, mn, mx);
                    break;
                }
                case VGPU_VK_CMD_SET_STENCIL_COMPARE_MASK: {
                    uint32_t fm = cr.read_u32(), mask = cr.read_u32();
                    hd.fn.cmdSetStencilCompareMask(cb, fm, mask);
                    break;
                }
                case VGPU_VK_CMD_SET_STENCIL_WRITE_MASK: {
                    uint32_t fm = cr.read_u32(), mask = cr.read_u32();
                    hd.fn.cmdSetStencilWriteMask(cb, fm, mask);
                    break;
                }
                case VGPU_VK_CMD_SET_STENCIL_REFERENCE: {
                    uint32_t fm = cr.read_u32(), ref = cr.read_u32();
                    hd.fn.cmdSetStencilReference(cb, fm, ref);
                    break;
                }
                case VGPU_VK_CMD_BIND_DESCRIPTOR_SETS: {
                    VkPipelineBindPoint bp = static_cast<VkPipelineBindPoint>(cr.read_u32());
                    uint64_t layout_id = cr.read_u64();
                    uint32_t first_set = cr.read_u32();
                    auto ds_ids = cr.read_array<uint64_t>();
                    auto dyn_offs = cr.read_array<uint32_t>();
                    std::vector<VkDescriptorSet> sets;
                    sets.reserve(ds_ids.size());
                    for (uint64_t id : ds_ids) sets.push_back(hd.desc_sets[id]);
                    hd.fn.cmdBindDescriptorSets(cb, bp, hd.pipe_layouts[layout_id], first_set,
                                                static_cast<uint32_t>(sets.size()), sets.data(),
                                                static_cast<uint32_t>(dyn_offs.size()), dyn_offs.data());
                    break;
                }
                case VGPU_VK_CMD_BIND_INDEX_BUFFER: {
                    uint64_t buf_id = cr.read_u64();
                    uint64_t off = cr.read_u64();
                    VkIndexType itype = static_cast<VkIndexType>(cr.read_u32());
                    hd.fn.cmdBindIndexBuffer(cb, hd.buffers[buf_id], off, itype);
                    break;
                }
                case VGPU_VK_CMD_BIND_VERTEX_BUFFERS: {
                    uint32_t first = cr.read_u32();
                    auto buf_ids = cr.read_array<uint64_t>();
                    auto offs = cr.read_array<VkDeviceSize>();
                    std::vector<VkBuffer> bufs;
                    bufs.reserve(buf_ids.size());
                    for (uint64_t id : buf_ids) bufs.push_back(hd.buffers[id]);
                    if (!bufs.empty())
                        hd.fn.cmdBindVertexBuffers(cb, first, static_cast<uint32_t>(bufs.size()),
                                                   bufs.data(), offs.data());
                    break;
                }
                case VGPU_VK_CMD_PUSH_CONSTANTS: {
                    uint64_t layout_id = cr.read_u64();
                    VkShaderStageFlags stages = cr.read_u32();
                    uint32_t offset = cr.read_u32();
                    auto bytes = cr.read_array<uint8_t>();
                    hd.fn.cmdPushConstants(cb, hd.pipe_layouts[layout_id], stages, offset,
                                           static_cast<uint32_t>(bytes.size()), bytes.data());
                    break;
                }
                case VGPU_VK_CMD_DRAW: {
                    uint32_t vc = cr.read_u32(), ic = cr.read_u32(), fv = cr.read_u32(), fi = cr.read_u32();
                    hd.fn.cmdDraw(cb, vc, ic, fv, fi);
                    break;
                }
                case VGPU_VK_CMD_DRAW_INDEXED: {
                    uint32_t idxc = cr.read_u32(), ic = cr.read_u32(), fidx = cr.read_u32();
                    int32_t vo = cr.read_i32();
                    uint32_t fi = cr.read_u32();
                    hd.fn.cmdDrawIndexed(cb, idxc, ic, fidx, vo, fi);
                    break;
                }
                case VGPU_VK_CMD_DRAW_INDIRECT: {
                    uint64_t bid = cr.read_u64(), off = cr.read_u64();
                    uint32_t cnt = cr.read_u32(), stride = cr.read_u32();
                    hd.fn.cmdDrawIndirect(cb, hd.buffers[bid], off, cnt, stride);
                    break;
                }
                case VGPU_VK_CMD_DRAW_INDEXED_INDIRECT: {
                    uint64_t bid = cr.read_u64(), off = cr.read_u64();
                    uint32_t cnt = cr.read_u32(), stride = cr.read_u32();
                    hd.fn.cmdDrawIndexedIndirect(cb, hd.buffers[bid], off, cnt, stride);
                    break;
                }
                case VGPU_VK_CMD_DISPATCH: {
                    uint32_t x = cr.read_u32(), y = cr.read_u32(), z = cr.read_u32();
                    hd.fn.cmdDispatch(cb, x, y, z);
                    break;
                }
                case VGPU_VK_CMD_DISPATCH_INDIRECT: {
                    uint64_t bid = cr.read_u64(), off = cr.read_u64();
                    hd.fn.cmdDispatchIndirect(cb, hd.buffers[bid], off);
                    break;
                }
                case VGPU_VK_CMD_COPY_BUFFER: {
                    uint64_t src = cr.read_u64(), dst = cr.read_u64();
                    auto regs = cr.read_array<VkBufferCopy>();
                    hd.fn.cmdCopyBuffer(cb, hd.buffers[src], hd.buffers[dst],
                                        static_cast<uint32_t>(regs.size()), regs.data());
                    break;
                }
                case VGPU_VK_CMD_COPY_IMAGE: {
                    uint64_t src = cr.read_u64(); VkImageLayout sl = static_cast<VkImageLayout>(cr.read_u32());
                    uint64_t dst = cr.read_u64(); VkImageLayout dl = static_cast<VkImageLayout>(cr.read_u32());
                    auto regs = cr.read_array<VkImageCopy>();
                    hd.fn.cmdCopyImage(cb, hd.images[src].image, sl, hd.images[dst].image, dl,
                                       static_cast<uint32_t>(regs.size()), regs.data());
                    break;
                }
                case VGPU_VK_CMD_BLIT_IMAGE: {
                    uint64_t src = cr.read_u64(); VkImageLayout sl = static_cast<VkImageLayout>(cr.read_u32());
                    uint64_t dst = cr.read_u64(); VkImageLayout dl = static_cast<VkImageLayout>(cr.read_u32());
                    auto regs = cr.read_array<VkImageBlit>();
                    VkFilter filt = static_cast<VkFilter>(cr.read_u32());
                    hd.fn.cmdBlitImage(cb, hd.images[src].image, sl, hd.images[dst].image, dl,
                                       static_cast<uint32_t>(regs.size()), regs.data(), filt);
                    break;
                }
                case VGPU_VK_CMD_COPY_BUFFER_TO_IMAGE: {
                    uint64_t src = cr.read_u64(), dst = cr.read_u64();
                    VkImageLayout dl = static_cast<VkImageLayout>(cr.read_u32());
                    auto regs = cr.read_array<VkBufferImageCopy>();
                    hd.fn.cmdCopyBufferToImage(cb, hd.buffers[src], hd.images[dst].image, dl,
                                               static_cast<uint32_t>(regs.size()), regs.data());
                    break;
                }
                case VGPU_VK_CMD_COPY_IMAGE_TO_BUFFER: {
                    uint64_t src = cr.read_u64();
                    VkImageLayout sl = static_cast<VkImageLayout>(cr.read_u32());
                    uint64_t dst = cr.read_u64();
                    auto regs = cr.read_array<VkBufferImageCopy>();
                    hd.fn.cmdCopyImageToBuffer(cb, hd.images[src].image, sl, hd.buffers[dst],
                                               static_cast<uint32_t>(regs.size()), regs.data());
                    break;
                }
                case VGPU_VK_CMD_RESOLVE_IMAGE: {
                    uint64_t src = cr.read_u64(); VkImageLayout sl = static_cast<VkImageLayout>(cr.read_u32());
                    uint64_t dst = cr.read_u64(); VkImageLayout dl = static_cast<VkImageLayout>(cr.read_u32());
                    auto regs = cr.read_array<VkImageResolve>();
                    hd.fn.cmdResolveImage(cb, hd.images[src].image, sl, hd.images[dst].image, dl,
                                          static_cast<uint32_t>(regs.size()), regs.data());
                    break;
                }
                case VGPU_VK_CMD_UPDATE_BUFFER: {
                    uint64_t dst = cr.read_u64(), off = cr.read_u64();
                    auto bytes = cr.read_array<uint8_t>();
                    hd.fn.cmdUpdateBuffer(cb, hd.buffers[dst], off, bytes.size(), bytes.data());
                    break;
                }
                case VGPU_VK_CMD_FILL_BUFFER: {
                    uint64_t dst = cr.read_u64(), off = cr.read_u64(), sz = cr.read_u64();
                    uint32_t data = cr.read_u32();
                    hd.fn.cmdFillBuffer(cb, hd.buffers[dst], off, sz, data);
                    break;
                }
                case VGPU_VK_CMD_CLEAR_COLOR_IMAGE: {
                    uint64_t img = cr.read_u64();
                    VkImageLayout layout = static_cast<VkImageLayout>(cr.read_u32());
                    VkClearColorValue cv{}; cr.read_pod(cv);
                    auto ranges = cr.read_array<VkImageSubresourceRange>();
                    hd.fn.cmdClearColorImage(cb, hd.images[img].image, layout, &cv,
                                             static_cast<uint32_t>(ranges.size()), ranges.data());
                    break;
                }
                case VGPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE: {
                    uint64_t img = cr.read_u64();
                    VkImageLayout layout = static_cast<VkImageLayout>(cr.read_u32());
                    VkClearDepthStencilValue ds{}; cr.read_pod(ds);
                    auto ranges = cr.read_array<VkImageSubresourceRange>();
                    hd.fn.cmdClearDepthStencilImage(cb, hd.images[img].image, layout, &ds,
                                                    static_cast<uint32_t>(ranges.size()), ranges.data());
                    break;
                }
                case VGPU_VK_CMD_CLEAR_ATTACHMENTS: {
                    auto atts = cr.read_array<VkClearAttachment>();
                    auto rects = cr.read_array<VkClearRect>();
                    hd.fn.cmdClearAttachments(cb, static_cast<uint32_t>(atts.size()), atts.data(),
                                              static_cast<uint32_t>(rects.size()), rects.data());
                    break;
                }
                case VGPU_VK_CMD_PIPELINE_BARRIER: {
                    VkPipelineStageFlags src_stage = cr.read_u32();
                    VkPipelineStageFlags dst_stage = cr.read_u32();
                    VkDependencyFlags dep = cr.read_u32();

                    uint32_t mb_cnt = cr.read_u32();
                    std::vector<VkMemoryBarrier> mbs(mb_cnt);
                    for (uint32_t i = 0; i < mb_cnt; ++i) {
                        mbs[i].sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
                        mbs[i].srcAccessMask = cr.read_u32();
                        mbs[i].dstAccessMask = cr.read_u32();
                    }

                    uint32_t bb_cnt = cr.read_u32();
                    std::vector<VkBufferMemoryBarrier> bbs(bb_cnt);
                    for (uint32_t i = 0; i < bb_cnt; ++i) {
                        bbs[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                        bbs[i].srcAccessMask = cr.read_u32();
                        bbs[i].dstAccessMask = cr.read_u32();
                        bbs[i].srcQueueFamilyIndex = cr.read_u32();
                        bbs[i].dstQueueFamilyIndex = cr.read_u32();
                        bbs[i].buffer = hd.buffers[cr.read_u64()];
                        bbs[i].offset = cr.read_u64();
                        bbs[i].size = cr.read_u64();
                    }

                    uint32_t ib_cnt = cr.read_u32();
                    std::vector<VkImageMemoryBarrier> ibs(ib_cnt);
                    for (uint32_t i = 0; i < ib_cnt; ++i) {
                        ibs[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        ibs[i].srcAccessMask = cr.read_u32();
                        ibs[i].dstAccessMask = cr.read_u32();
                        ibs[i].oldLayout = static_cast<VkImageLayout>(cr.read_u32());
                        ibs[i].newLayout = static_cast<VkImageLayout>(cr.read_u32());
                        ibs[i].srcQueueFamilyIndex = cr.read_u32();
                        ibs[i].dstQueueFamilyIndex = cr.read_u32();
                        ibs[i].image = hd.images[cr.read_u64()].image;
                        cr.read_pod(ibs[i].subresourceRange);
                        /* Swapchain images in guest use PRESENT_SRC_KHR; map to SHADER_READ_ONLY_OPTIMAL */
                        if (ibs[i].oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                            ibs[i].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        if (ibs[i].newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                            ibs[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    }

                    hd.fn.cmdPipelineBarrier(cb, src_stage, dst_stage, dep,
                                             mb_cnt, mbs.data(),
                                             bb_cnt, bbs.data(),
                                             ib_cnt, ibs.data());
                    break;
                }
                default:
                    std::fprintf(stderr, "[vk] unknown cmd op %u\n", cop);
                    hd.fn.endCommandBuffer(cb);
                    return VK_ERROR_UNKNOWN;
            }
        }
        return hd.fn.endCommandBuffer(cb);
    }

    void dispatch_call(uint32_t client_id, const uint8_t* payload, uint32_t len) {
        if (len < sizeof(vgpu_vk_req_header)) return;
        vgpu_vk_req_header rh{};
        std::memcpy(&rh, payload, sizeof(rh));
        ByteReader r(payload + sizeof(rh), len - sizeof(rh));
        ByteWriter w;
        VkResult res = VK_SUCCESS;
        bool sync = (rh.flags & VGPU_VK_FLAG_SYNC) != 0;

        auto& client = clients[client_id];
        client.id = client_id;

        auto get_dev = [&](uint64_t dev_id) -> HostDevice* {
            auto it = client.devices.find(dev_id);
            return it != client.devices.end() ? &it->second : nullptr;
        };

        switch (rh.op) {
            case VGPU_VK_OP_GET_PHYS_INFO: {
                w.write_pod(phys_props);
                w.write_pod(phys_feats);
                w.write_pod(phys_mem_props);
                w.write_array(queue_families.data(), static_cast<uint32_t>(queue_families.size()));
                w.write_u32(probe_host_ptr_mem_type_bits);
                w.write_u32(has_ext_host_memory ? 1u : 0u);
                break;
            }
            case VGPU_VK_OP_GET_FORMAT_PROPS: {
                VkFormat fmt = static_cast<VkFormat>(r.read_u32());
                VkFormatProperties fp{};
                inst_fn.getPhysicalDeviceFormatProperties(phys_dev, fmt, &fp);
                w.write_pod(fp);
                break;
            }
            case VGPU_VK_OP_GET_IMAGE_FORMAT_PROPS: {
                VkFormat fmt = static_cast<VkFormat>(r.read_u32());
                VkImageType itype = static_cast<VkImageType>(r.read_u32());
                VkImageTiling tiling = static_cast<VkImageTiling>(r.read_u32());
                VkImageUsageFlags usage = r.read_u32();
                VkImageCreateFlags flags = r.read_u32();
                VkImageFormatProperties ifp{};
                res = inst_fn.getPhysicalDeviceImageFormatProperties(phys_dev, fmt, itype, tiling, usage, flags, &ifp);
                w.write_pod(ifp);
                break;
            }
            case VGPU_VK_OP_CREATE_DEVICE: {
                uint64_t dev_id = r.read_u64();
                HostDevice hd{};
                res = create_host_device(hd);
                if (res == VK_SUCCESS) {
                    w.write_u32(hd.host_ptr_mem_type_bits);
                    client.devices[dev_id] = std::move(hd);
                    if (verbose) std::fprintf(stderr, "[vk] client #%u created VkDevice id=%llu (%s)\n",
                                              client_id, (unsigned long long)dev_id, backend_name.c_str());
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_DEVICE: {
                uint64_t dev_id = r.read_u64();
                if (auto it = client.devices.find(dev_id); it != client.devices.end()) {
                    destroy_host_device(it->second);
                    client.devices.erase(it);
                }
                break;
            }
            case VGPU_VK_OP_DEVICE_WAIT_IDLE: {
                if (auto* hd = get_dev(r.read_u64())) res = hd->fn.deviceWaitIdle(hd->device);
                break;
            }
            case VGPU_VK_OP_QUEUE_WAIT_IDLE: {
                if (auto* hd = get_dev(r.read_u64())) res = hd->fn.queueWaitIdle(hd->queue);
                break;
            }
            case VGPU_VK_OP_ALLOCATE_MEMORY: {
                uint64_t dev_id = r.read_u64();
                uint64_t mem_id = r.read_u64();
                uint64_t alloc_size = r.read_u64();
                uint32_t mem_type = r.read_u32();
                uint32_t is_shm = r.read_u32();
                uint64_t shm_off = r.read_u64();
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                VkMemoryAllocateInfo mai{};
                mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                mai.allocationSize = alloc_size;
                /* Map guest virtual memTypes (0=DEVICE_LOCAL, 1=HOST_VISIBLE) onto host ICD memTypes */
                uint32_t host_dev_type = 0;
                for (uint32_t i = 0; i < phys_mem_props.memoryTypeCount; ++i) {
                    if (phys_mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
                        host_dev_type = i;
                        break;
                    }
                }
                mai.memoryTypeIndex = is_shm
                    ? (hd->host_ptr_mem_type_bits ? static_cast<uint32_t>(__builtin_ctz(hd->host_ptr_mem_type_bits)) : host_dev_type)
                    : host_dev_type;

                VkImportMemoryHostPointerInfoEXT imp{};
                if (is_shm && has_ext_host_memory && shm_base &&
                    shm_off >= VGPU_SHM_POOL_OFFSET &&
                    shm_off + alloc_size <= shm_size) {
                    void* ptr = static_cast<uint8_t*>(shm_base) + shm_off;
                    imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
                    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
                    imp.pHostPointer = ptr;
                    mai.pNext = &imp;
                }

                VkDeviceMemory mem = VK_NULL_HANDLE;
                res = hd->fn.allocateMemory(hd->device, &mai, nullptr, &mem);
                if (res == VK_SUCCESS) {
                    hd->memories[mem_id] = mem;
                } else {
                    std::fprintf(stderr, "[vk] vkAllocateMemory(size=%llu, type=%u, shm=%u, off=0x%llx) failed: %d\n",
                                 (unsigned long long)alloc_size, mai.memoryTypeIndex, is_shm,
                                 (unsigned long long)shm_off, res);
                }
                break;
            }
            case VGPU_VK_OP_FREE_MEMORY: {
                uint64_t dev_id = r.read_u64(), mem_id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->memories.find(mem_id); it != hd->memories.end()) {
                        hd->fn.freeMemory(hd->device, it->second, nullptr);
                        hd->memories.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_BUFFER: {
                uint64_t dev_id = r.read_u64(), buf_id = r.read_u64();
                VkBufferCreateFlags flags = r.read_u32();
                uint64_t size = r.read_u64();
                VkBufferUsageFlags usage = r.read_u32();
                VkSharingMode sharing = static_cast<VkSharingMode>(r.read_u32());
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                VkBufferCreateInfo bci{};
                bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                bci.flags = flags;
                bci.size = size;
                bci.usage = usage;
                bci.sharingMode = sharing;

                VkBuffer buf = VK_NULL_HANDLE;
                res = hd->fn.createBuffer(hd->device, &bci, nullptr, &buf);
                VkMemoryRequirements req{};
                if (res == VK_SUCCESS) {
                    hd->buffers[buf_id] = buf;
                    hd->fn.getBufferMemoryRequirements(hd->device, buf, &req);
                }
                w.write_pod(req);
                break;
            }
            case VGPU_VK_OP_DESTROY_BUFFER: {
                uint64_t dev_id = r.read_u64(), buf_id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->buffers.find(buf_id); it != hd->buffers.end()) {
                        hd->fn.destroyBuffer(hd->device, it->second, nullptr);
                        hd->buffers.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_BIND_BUFFER_MEMORY: {
                uint64_t dev_id = r.read_u64(), buf_id = r.read_u64(), mem_id = r.read_u64(), off = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    res = hd->fn.bindBufferMemory(hd->device, hd->buffers[buf_id], hd->memories[mem_id], off);
                }
                break;
            }
            case VGPU_VK_OP_CREATE_IMAGE: {
                uint64_t dev_id = r.read_u64(), img_id = r.read_u64(), host_res_id = r.read_u64();
                VkImageCreateInfo ici{};
                ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ici.flags = r.read_u32();
                ici.imageType = static_cast<VkImageType>(r.read_u32());
                ici.format = static_cast<VkFormat>(r.read_u32());
                r.read_pod(ici.extent);
                ici.mipLevels = r.read_u32();
                ici.arrayLayers = r.read_u32();
                ici.samples = static_cast<VkSampleCountFlagBits>(r.read_u32());
                ici.tiling = static_cast<VkImageTiling>(r.read_u32());
                ici.usage = r.read_u32();
                ici.sharingMode = static_cast<VkSharingMode>(r.read_u32());
                ici.initialLayout = static_cast<VkImageLayout>(r.read_u32());

                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                VkExternalMemoryImageCreateInfo extMemImg{};
                VkExportMetalObjectCreateInfoEXT expMetalObj{};
                if (host_res_id != 0) {
                    ici.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
                    if (has_ext_metal_memory) {
                        /* Add STORAGE_BIT when format supports it so KosmicKrisp disables AGX
                         * lossless compression and matches our MTLHeap placement alias. */
                        VkFormatProperties fp{};
                        inst_fn.getPhysicalDeviceFormatProperties(phys_dev, ici.format, &fp);
                        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
                            ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
                        }
                        extMemImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
                        extMemImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT;
                        ici.pNext = &extMemImg;
                    } else if (has_ext_metal_objects) {
                        expMetalObj.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT;
                        expMetalObj.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
                        ici.pNext = &expMetalObj;
                    }
                }

                VkImage img = VK_NULL_HANDLE;
                res = hd->fn.createImage(hd->device, &ici, nullptr, &img);
                VkMemoryRequirements req{};
                if (res == VK_SUCCESS) {
                    hd->fn.getImageMemoryRequirements(hd->device, img, &req);
                    ImageEntry entry{};
                    entry.image = img;
                    entry.host_resource_id = host_res_id;
                    entry.width = ici.extent.width;
                    entry.height = ici.extent.height;
                    entry.drm_format = vk_format_to_drm_fourcc(ici.format);

                    if (host_res_id != 0) {
                        /* Allocate dedicated backing memory & export zero-copy id<MTLTexture> */
                        VkMemoryDedicatedAllocateInfo dai{};
                        dai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
                        dai.image = img;

                        VkExportMemoryAllocateInfo eai{};
                        eai.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
                        eai.pNext = &dai;
                        eai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT;

                        VkMemoryAllocateInfo mai{};
                        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                        mai.pNext = has_ext_metal_memory ? static_cast<const void*>(&eai)
                                                         : static_cast<const void*>(&dai);
                        mai.allocationSize = req.size;
                        mai.memoryTypeIndex = static_cast<uint32_t>(__builtin_ctz(req.memoryTypeBits));

                        VkDeviceMemory imem = VK_NULL_HANDLE;
                        res = hd->fn.allocateMemory(hd->device, &mai, nullptr, &imem);
                        if (res == VK_SUCCESS) {
                            res = hd->fn.bindImageMemory(hd->device, img, imem, 0);
                            entry.dedicated_mem = imem;
                        }

                        void* mtlTex = nullptr;
                        if (res == VK_SUCCESS) {
                            if (has_ext_metal_memory && hd->fn.getMemoryMetalHandleEXT) {
                                VkMemoryGetMetalHandleInfoEXT gmhi{};
                                gmhi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO_EXT;
                                gmhi.memory = imem;
                                gmhi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT;
                                hd->fn.getMemoryMetalHandleEXT(hd->device, &gmhi, &mtlTex);
                            } else if (has_ext_metal_objects && hd->fn.exportMetalObjectsEXT) {
                                VkExportMetalTextureInfoEXT ti{};
                                ti.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT;
                                ti.image = img;
                                ti.plane = VK_IMAGE_ASPECT_COLOR_BIT;
                                VkExportMetalObjectsInfoEXT eo{};
                                eo.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT;
                                eo.pNext = &ti;
                                hd->fn.exportMetalObjectsEXT(hd->device, &eo);
                                mtlTex = ti.mtlTexture;
                            }
                        }

                        if (mtlTex && cbs.register_texture) {
                            cbs.register_texture(cbs.ctx, host_res_id, mtlTex,
                                                 entry.width, entry.height, entry.drm_format);
                            if (verbose) {
                                std::fprintf(stderr, "[vk] exported zero-copy MTLTexture=%p for host_res_id=%llu (%ux%u)\n",
                                             mtlTex, (unsigned long long)host_res_id, entry.width, entry.height);
                            }
                        } else {
                            std::fprintf(stderr, "[vk] WARNING: failed to export MTLTexture for host_res_id=%llu (r=%d)\n",
                                         (unsigned long long)host_res_id, res);
                        }
                    }

                    hd->images[img_id] = entry;
                }
                w.write_pod(req);
                break;
            }
            case VGPU_VK_OP_DESTROY_IMAGE: {
                uint64_t dev_id = r.read_u64(), img_id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->images.find(img_id); it != hd->images.end()) {
                        if (it->second.host_resource_id != 0 && cbs.unregister_texture) {
                            cbs.unregister_texture(cbs.ctx, it->second.host_resource_id);
                        }
                        hd->fn.destroyImage(hd->device, it->second.image, nullptr);
                        if (it->second.dedicated_mem != VK_NULL_HANDLE) {
                            hd->fn.freeMemory(hd->device, it->second.dedicated_mem, nullptr);
                        }
                        hd->images.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_BIND_IMAGE_MEMORY: {
                uint64_t dev_id = r.read_u64(), img_id = r.read_u64(), mem_id = r.read_u64(), off = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    auto it = hd->images.find(img_id);
                    if (it != hd->images.end() && it->second.dedicated_mem == VK_NULL_HANDLE) {
                        res = hd->fn.bindImageMemory(hd->device, it->second.image, hd->memories[mem_id], off);
                    }
                }
                break;
            }
            case VGPU_VK_OP_GET_IMAGE_SUBRESOURCE_LAYOUT: {
                uint64_t dev_id = r.read_u64(), img_id = r.read_u64();
                VkImageSubresource sub{}; r.read_pod(sub);
                VkSubresourceLayout layout{};
                if (auto* hd = get_dev(dev_id)) {
                    hd->fn.getImageSubresourceLayout(hd->device, hd->images[img_id].image, &sub, &layout);
                }
                w.write_pod(layout);
                break;
            }
            case VGPU_VK_OP_CREATE_IMAGE_VIEW: {
                uint64_t dev_id = r.read_u64(), view_id = r.read_u64(), img_id = r.read_u64();
                VkImageViewCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                ci.flags = r.read_u32();
                ci.viewType = static_cast<VkImageViewType>(r.read_u32());
                ci.format = static_cast<VkFormat>(r.read_u32());
                r.read_pod(ci.components);
                r.read_pod(ci.subresourceRange);
                if (auto* hd = get_dev(dev_id)) {
                    auto img_it = hd->images.find(img_id);
                    if (img_it != hd->images.end() && img_it->second.image != VK_NULL_HANDLE) {
                        ci.image = img_it->second.image;
                        VkImageView iv = VK_NULL_HANDLE;
                        res = hd->fn.createImageView(hd->device, &ci, nullptr, &iv);
                        if (res == VK_SUCCESS) hd->image_views[view_id] = iv;
                        else std::fprintf(stderr, "[vk] vkCreateImageView failed: %d (img=%llu fmt=%d)\n",
                                          res, (unsigned long long)img_id, (int)ci.format);
                    }
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_IMAGE_VIEW: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->image_views.find(id); it != hd->image_views.end()) {
                        hd->fn.destroyImageView(hd->device, it->second, nullptr);
                        hd->image_views.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_SAMPLER: {
                uint64_t dev_id = r.read_u64(), samp_id = r.read_u64();
                VkSamplerCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                ci.flags = r.read_u32();
                ci.magFilter = static_cast<VkFilter>(r.read_u32());
                ci.minFilter = static_cast<VkFilter>(r.read_u32());
                ci.mipmapMode = static_cast<VkSamplerMipmapMode>(r.read_u32());
                ci.addressModeU = static_cast<VkSamplerAddressMode>(r.read_u32());
                ci.addressModeV = static_cast<VkSamplerAddressMode>(r.read_u32());
                ci.addressModeW = static_cast<VkSamplerAddressMode>(r.read_u32());
                ci.mipLodBias = r.read_f32();
                ci.anisotropyEnable = r.read_u32();
                ci.maxAnisotropy = r.read_f32();
                ci.compareEnable = r.read_u32();
                ci.compareOp = static_cast<VkCompareOp>(r.read_u32());
                ci.minLod = r.read_f32();
                ci.maxLod = r.read_f32();
                ci.borderColor = static_cast<VkBorderColor>(r.read_u32());
                ci.unnormalizedCoordinates = r.read_u32();
                if (auto* hd = get_dev(dev_id)) {
                    VkSampler s = VK_NULL_HANDLE;
                    res = hd->fn.createSampler(hd->device, &ci, nullptr, &s);
                    if (res == VK_SUCCESS) hd->samplers[samp_id] = s;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_SAMPLER: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->samplers.find(id); it != hd->samplers.end()) {
                        hd->fn.destroySampler(hd->device, it->second, nullptr);
                        hd->samplers.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_SHADER_MODULE: {
                uint64_t dev_id = r.read_u64(), sm_id = r.read_u64();
                auto code = r.read_array<uint32_t>();
                if (auto* hd = get_dev(dev_id)) {
                    VkShaderModuleCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                    ci.codeSize = code.size() * sizeof(uint32_t);
                    ci.pCode = code.data();
                    VkShaderModule sm = VK_NULL_HANDLE;
                    res = hd->fn.createShaderModule(hd->device, &ci, nullptr, &sm);
                    if (res == VK_SUCCESS) hd->shader_modules[sm_id] = sm;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_SHADER_MODULE: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->shader_modules.find(id); it != hd->shader_modules.end()) {
                        hd->fn.destroyShaderModule(hd->device, it->second, nullptr);
                        hd->shader_modules.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_RENDER_PASS: {
                uint64_t dev_id = r.read_u64(), rp_id = r.read_u64();
                VkRenderPassCreateFlags flags = r.read_u32();
                auto atts = r.read_array<VkAttachmentDescription>();
                for (auto& a : atts) {
                    if (a.initialLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                        a.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    if (a.finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                        a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                }

                uint32_t sp_cnt = r.read_u32();
                struct SpStorage {
                    std::vector<VkAttachmentReference> inputs, colors, resolves;
                    bool has_depth = false;
                    VkAttachmentReference depth{};
                    std::vector<uint32_t> preserves;
                };
                std::vector<SpStorage> sp_store(sp_cnt);
                std::vector<VkSubpassDescription> sps(sp_cnt);
                for (uint32_t i = 0; i < sp_cnt; ++i) {
                    sps[i].flags = r.read_u32();
                    sps[i].pipelineBindPoint = static_cast<VkPipelineBindPoint>(r.read_u32());
                    sp_store[i].inputs = r.read_array<VkAttachmentReference>();
                    sp_store[i].colors = r.read_array<VkAttachmentReference>();
                    sp_store[i].resolves = r.read_array<VkAttachmentReference>();
                    sp_store[i].has_depth = r.read_u8() != 0;
                    if (sp_store[i].has_depth) r.read_pod(sp_store[i].depth);
                    sp_store[i].preserves = r.read_array<uint32_t>();

                    sps[i].inputAttachmentCount = static_cast<uint32_t>(sp_store[i].inputs.size());
                    sps[i].pInputAttachments = sp_store[i].inputs.data();
                    sps[i].colorAttachmentCount = static_cast<uint32_t>(sp_store[i].colors.size());
                    sps[i].pColorAttachments = sp_store[i].colors.data();
                    sps[i].pResolveAttachments = sp_store[i].resolves.empty() ? nullptr : sp_store[i].resolves.data();
                    sps[i].pDepthStencilAttachment = sp_store[i].has_depth ? &sp_store[i].depth : nullptr;
                    sps[i].preserveAttachmentCount = static_cast<uint32_t>(sp_store[i].preserves.size());
                    sps[i].pPreserveAttachments = sp_store[i].preserves.data();
                }
                auto deps = r.read_array<VkSubpassDependency>();

                if (auto* hd = get_dev(dev_id)) {
                    VkRenderPassCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
                    ci.flags = flags;
                    ci.attachmentCount = static_cast<uint32_t>(atts.size());
                    ci.pAttachments = atts.data();
                    ci.subpassCount = sp_cnt;
                    ci.pSubpasses = sps.data();
                    ci.dependencyCount = static_cast<uint32_t>(deps.size());
                    ci.pDependencies = deps.data();
                    VkRenderPass rp = VK_NULL_HANDLE;
                    res = hd->fn.createRenderPass(hd->device, &ci, nullptr, &rp);
                    if (res == VK_SUCCESS) hd->render_passes[rp_id] = rp;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_RENDER_PASS: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->render_passes.find(id); it != hd->render_passes.end()) {
                        hd->fn.destroyRenderPass(hd->device, it->second, nullptr);
                        hd->render_passes.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_FRAMEBUFFER: {
                uint64_t dev_id = r.read_u64(), fb_id = r.read_u64(), rp_id = r.read_u64();
                VkFramebufferCreateFlags flags = r.read_u32();
                auto iv_ids = r.read_array<uint64_t>();
                uint32_t width = r.read_u32(), height = r.read_u32(), layers = r.read_u32();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkImageView> ivs;
                    ivs.reserve(iv_ids.size());
                    for (uint64_t id : iv_ids) ivs.push_back(hd->image_views[id]);
                    VkFramebufferCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                    ci.flags = flags;
                    ci.renderPass = hd->render_passes[rp_id];
                    ci.attachmentCount = static_cast<uint32_t>(ivs.size());
                    ci.pAttachments = ivs.data();
                    ci.width = width;
                    ci.height = height;
                    ci.layers = layers;
                    VkFramebuffer fb = VK_NULL_HANDLE;
                    res = hd->fn.createFramebuffer(hd->device, &ci, nullptr, &fb);
                    if (res == VK_SUCCESS) hd->framebuffers[fb_id] = fb;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_FRAMEBUFFER: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->framebuffers.find(id); it != hd->framebuffers.end()) {
                        hd->fn.destroyFramebuffer(hd->device, it->second, nullptr);
                        hd->framebuffers.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_DESCRIPTOR_SET_LAYOUT: {
                uint64_t dev_id = r.read_u64(), dsl_id = r.read_u64();
                VkDescriptorSetLayoutCreateFlags flags = r.read_u32();
                uint32_t bcnt = r.read_u32();
                std::vector<VkDescriptorSetLayoutBinding> bindings(bcnt);
                std::vector<std::vector<VkSampler>> imm_samps(bcnt);
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }
                for (uint32_t i = 0; i < bcnt; ++i) {
                    bindings[i].binding = r.read_u32();
                    bindings[i].descriptorType = static_cast<VkDescriptorType>(r.read_u32());
                    bindings[i].descriptorCount = r.read_u32();
                    bindings[i].stageFlags = r.read_u32();
                    auto sids = r.read_array<uint64_t>();
                    if (!sids.empty()) {
                        for (uint64_t sid : sids) imm_samps[i].push_back(hd->samplers[sid]);
                        bindings[i].pImmutableSamplers = imm_samps[i].data();
                    }
                }
                VkDescriptorSetLayoutCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                ci.flags = flags;
                ci.bindingCount = bcnt;
                ci.pBindings = bindings.data();
                VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
                res = hd->fn.createDescriptorSetLayout(hd->device, &ci, nullptr, &dsl);
                if (res == VK_SUCCESS) hd->desc_layouts[dsl_id] = dsl;
                break;
            }
            case VGPU_VK_OP_DESTROY_DESCRIPTOR_SET_LAYOUT: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->desc_layouts.find(id); it != hd->desc_layouts.end()) {
                        hd->fn.destroyDescriptorSetLayout(hd->device, it->second, nullptr);
                        hd->desc_layouts.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_DESCRIPTOR_POOL: {
                uint64_t dev_id = r.read_u64(), dp_id = r.read_u64();
                VkDescriptorPoolCreateFlags flags = r.read_u32();
                uint32_t max_sets = r.read_u32();
                auto sizes = r.read_array<VkDescriptorPoolSize>();
                if (auto* hd = get_dev(dev_id)) {
                    VkDescriptorPoolCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
                    ci.flags = flags | VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
                    ci.maxSets = max_sets;
                    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
                    ci.pPoolSizes = sizes.data();
                    VkDescriptorPool dp = VK_NULL_HANDLE;
                    res = hd->fn.createDescriptorPool(hd->device, &ci, nullptr, &dp);
                    if (res == VK_SUCCESS) hd->desc_pools[dp_id] = dp;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_DESCRIPTOR_POOL: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->desc_pools.find(id); it != hd->desc_pools.end()) {
                        hd->fn.destroyDescriptorPool(hd->device, it->second, nullptr);
                        hd->desc_pools.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_RESET_DESCRIPTOR_POOL: {
                uint64_t dev_id = r.read_u64(), dp_id = r.read_u64();
                uint32_t flags = r.read_u32();
                if (auto* hd = get_dev(dev_id)) {
                    res = hd->fn.resetDescriptorPool(hd->device, hd->desc_pools[dp_id], flags);
                }
                break;
            }
            case VGPU_VK_OP_ALLOCATE_DESCRIPTOR_SETS: {
                uint64_t dev_id = r.read_u64(), dp_id = r.read_u64();
                auto layout_ids = r.read_array<uint64_t>();
                auto out_ds_ids = r.read_array<uint64_t>();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkDescriptorSetLayout> dsls;
                    for (uint64_t lid : layout_ids) dsls.push_back(hd->desc_layouts[lid]);
                    std::vector<VkDescriptorSet> sets(dsls.size(), VK_NULL_HANDLE);
                    VkDescriptorSetAllocateInfo ai{};
                    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                    ai.descriptorPool = hd->desc_pools[dp_id];
                    ai.descriptorSetCount = static_cast<uint32_t>(dsls.size());
                    ai.pSetLayouts = dsls.data();
                    res = hd->fn.allocateDescriptorSets(hd->device, &ai, sets.data());
                    if (res == VK_SUCCESS) {
                        for (size_t i = 0; i < sets.size() && i < out_ds_ids.size(); ++i) {
                            hd->desc_sets[out_ds_ids[i]] = sets[i];
                        }
                    }
                }
                break;
            }
            case VGPU_VK_OP_FREE_DESCRIPTOR_SETS: {
                uint64_t dev_id = r.read_u64(), dp_id = r.read_u64();
                auto ds_ids = r.read_array<uint64_t>();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkDescriptorSet> sets;
                    for (uint64_t id : ds_ids) {
                        if (auto it = hd->desc_sets.find(id); it != hd->desc_sets.end()) {
                            sets.push_back(it->second);
                            hd->desc_sets.erase(it);
                        }
                    }
                    if (!sets.empty()) {
                        hd->fn.freeDescriptorSets(hd->device, hd->desc_pools[dp_id],
                                                  static_cast<uint32_t>(sets.size()), sets.data());
                    }
                }
                break;
            }
            case VGPU_VK_OP_UPDATE_DESCRIPTOR_SETS: {
                uint64_t dev_id = r.read_u64();
                uint32_t wcnt = r.read_u32();
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }
                std::vector<VkWriteDescriptorSet> valid_writes;
                valid_writes.reserve(wcnt);
                std::vector<std::vector<VkDescriptorImageInfo>> img_infos(wcnt);
                std::vector<std::vector<VkDescriptorBufferInfo>> buf_infos(wcnt);
                for (uint32_t i = 0; i < wcnt; ++i) {
                    uint64_t ds_id = r.read_u64();
                    VkWriteDescriptorSet wr{};
                    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    auto ds_it = hd->desc_sets.find(ds_id);
                    wr.dstSet = (ds_it != hd->desc_sets.end()) ? ds_it->second : VK_NULL_HANDLE;
                    wr.dstBinding = r.read_u32();
                    wr.dstArrayElement = r.read_u32();
                    wr.descriptorCount = r.read_u32();
                    wr.descriptorType = static_cast<VkDescriptorType>(r.read_u32());
                    uint32_t kind = r.read_u32(); /* 1=image, 2=buffer */
                    bool valid = (wr.dstSet != VK_NULL_HANDLE) && (wr.descriptorCount > 0);
                    if (kind == 1) {
                        uint32_t n = r.read_u32();
                        img_infos[i].resize(n);
                        for (uint32_t j = 0; j < n; ++j) {
                            uint64_t sid = r.read_u64(), ivid = r.read_u64();
                            auto sit = sid ? hd->samplers.find(sid) : hd->samplers.end();
                            auto vit = ivid ? hd->image_views.find(ivid) : hd->image_views.end();
                            img_infos[i][j].sampler = (sit != hd->samplers.end()) ? sit->second : VK_NULL_HANDLE;
                            img_infos[i][j].imageView = (vit != hd->image_views.end()) ? vit->second : VK_NULL_HANDLE;
                            img_infos[i][j].imageLayout = static_cast<VkImageLayout>(r.read_u32());
                            if (wr.descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER &&
                                img_infos[i][j].imageView == VK_NULL_HANDLE) {
                                valid = false;
                            }
                        }
                        wr.pImageInfo = img_infos[i].data();
                        if (n < wr.descriptorCount) valid = false;
                    } else if (kind == 2) {
                        uint32_t n = r.read_u32();
                        buf_infos[i].resize(n);
                        for (uint32_t j = 0; j < n; ++j) {
                            uint64_t bid = r.read_u64();
                            auto bit = hd->buffers.find(bid);
                            buf_infos[i][j].buffer = (bit != hd->buffers.end()) ? bit->second : VK_NULL_HANDLE;
                            buf_infos[i][j].offset = r.read_u64();
                            buf_infos[i][j].range = r.read_u64();
                            if (buf_infos[i][j].buffer == VK_NULL_HANDLE) valid = false;
                        }
                        wr.pBufferInfo = buf_infos[i].data();
                        if (n < wr.descriptorCount) valid = false;
                    } else {
                        valid = false;
                    }
                    if (valid) {
                        valid_writes.push_back(wr);
                    } else if (verbose) {
                        std::fprintf(stderr, "[vk] skipped incomplete descriptor write (ds=%llu type=%d kind=%u)\n",
                                     (unsigned long long)ds_id, (int)wr.descriptorType, kind);
                    }
                }
                if (!valid_writes.empty()) {
                    hd->fn.updateDescriptorSets(hd->device, static_cast<uint32_t>(valid_writes.size()),
                                                valid_writes.data(), 0, nullptr);
                }
                break;
            }
            case VGPU_VK_OP_CREATE_PIPELINE_LAYOUT: {
                uint64_t dev_id = r.read_u64(), pl_id = r.read_u64();
                VkPipelineLayoutCreateFlags flags = r.read_u32();
                auto dsl_ids = r.read_array<uint64_t>();
                auto pcs = r.read_array<VkPushConstantRange>();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkDescriptorSetLayout> dsls;
                    for (uint64_t id : dsl_ids) dsls.push_back(hd->desc_layouts[id]);
                    VkPipelineLayoutCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                    ci.flags = flags;
                    ci.setLayoutCount = static_cast<uint32_t>(dsls.size());
                    ci.pSetLayouts = dsls.data();
                    ci.pushConstantRangeCount = static_cast<uint32_t>(pcs.size());
                    ci.pPushConstantRanges = pcs.data();
                    VkPipelineLayout pl = VK_NULL_HANDLE;
                    res = hd->fn.createPipelineLayout(hd->device, &ci, nullptr, &pl);
                    if (res == VK_SUCCESS) hd->pipe_layouts[pl_id] = pl;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_PIPELINE_LAYOUT: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->pipe_layouts.find(id); it != hd->pipe_layouts.end()) {
                        hd->fn.destroyPipelineLayout(hd->device, it->second, nullptr);
                        hd->pipe_layouts.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_GRAPHICS_PIPELINE: {
                uint64_t dev_id = r.read_u64(), pipe_id = r.read_u64();
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                VkGraphicsPipelineCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                ci.flags = r.read_u32();

                uint32_t stage_cnt = r.read_u32();
                std::vector<VkPipelineShaderStageCreateInfo> stages(stage_cnt);
                std::vector<std::string> stage_names(stage_cnt);
                std::vector<VkSpecializationInfo> spec_infos(stage_cnt);
                std::vector<std::vector<VkSpecializationMapEntry>> spec_maps(stage_cnt);
                std::vector<std::vector<uint8_t>> spec_data(stage_cnt);
                for (uint32_t i = 0; i < stage_cnt; ++i) {
                    stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                    stages[i].flags = r.read_u32();
                    stages[i].stage = static_cast<VkShaderStageFlagBits>(r.read_u32());
                    stages[i].module = hd->shader_modules[r.read_u64()];
                    stage_names[i] = r.read_string();
                    stages[i].pName = stage_names[i].c_str();
                    if (r.read_u8() != 0) {
                        spec_maps[i] = r.read_array<VkSpecializationMapEntry>();
                        spec_data[i] = r.read_array<uint8_t>();
                        spec_infos[i].mapEntryCount = static_cast<uint32_t>(spec_maps[i].size());
                        spec_infos[i].pMapEntries = spec_maps[i].data();
                        spec_infos[i].dataSize = spec_data[i].size();
                        spec_infos[i].pData = spec_data[i].data();
                        stages[i].pSpecializationInfo = &spec_infos[i];
                    }
                }
                ci.stageCount = stage_cnt;
                ci.pStages = stages.data();

                VkPipelineVertexInputStateCreateInfo vi{};
                std::vector<VkVertexInputBindingDescription> vbinds;
                std::vector<VkVertexInputAttributeDescription> vattrs;
                if (r.read_u8() != 0) {
                    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                    vbinds = r.read_array<VkVertexInputBindingDescription>();
                    vattrs = r.read_array<VkVertexInputAttributeDescription>();
                    vi.vertexBindingDescriptionCount = static_cast<uint32_t>(vbinds.size());
                    vi.pVertexBindingDescriptions = vbinds.data();
                    vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(vattrs.size());
                    vi.pVertexAttributeDescriptions = vattrs.data();
                    ci.pVertexInputState = &vi;
                }

                VkPipelineInputAssemblyStateCreateInfo ia{};
                if (r.read_u8() != 0) {
                    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                    ia.topology = static_cast<VkPrimitiveTopology>(r.read_u32());
                    ia.primitiveRestartEnable = r.read_u32();
                    ci.pInputAssemblyState = &ia;
                }

                VkPipelineViewportStateCreateInfo vp{};
                std::vector<VkViewport> vps;
                std::vector<VkRect2D> scs;
                if (r.read_u8() != 0) {
                    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                    vp.viewportCount = r.read_u32();
                    vps = r.read_array<VkViewport>();
                    vp.scissorCount = r.read_u32();
                    scs = r.read_array<VkRect2D>();
                    vp.pViewports = vps.empty() ? nullptr : vps.data();
                    vp.pScissors = scs.empty() ? nullptr : scs.data();
                    ci.pViewportState = &vp;
                }

                VkPipelineRasterizationStateCreateInfo rs{};
                if (r.read_u8() != 0) {
                    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                    rs.depthClampEnable = r.read_u32();
                    rs.rasterizerDiscardEnable = r.read_u32();
                    rs.polygonMode = static_cast<VkPolygonMode>(r.read_u32());
                    rs.cullMode = r.read_u32();
                    rs.frontFace = static_cast<VkFrontFace>(r.read_u32());
                    rs.depthBiasEnable = r.read_u32();
                    rs.depthBiasConstantFactor = r.read_f32();
                    rs.depthBiasClamp = r.read_f32();
                    rs.depthBiasSlopeFactor = r.read_f32();
                    rs.lineWidth = r.read_f32();
                    ci.pRasterizationState = &rs;
                }

                VkPipelineMultisampleStateCreateInfo ms{};
                if (r.read_u8() != 0) {
                    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                    ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(r.read_u32());
                    ms.sampleShadingEnable = r.read_u32();
                    ms.minSampleShading = r.read_f32();
                    ms.alphaToCoverageEnable = r.read_u32();
                    ms.alphaToOneEnable = r.read_u32();
                    ci.pMultisampleState = &ms;
                }

                VkPipelineDepthStencilStateCreateInfo ds{};
                if (r.read_u8() != 0) {
                    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                    ds.depthTestEnable = r.read_u32();
                    ds.depthWriteEnable = r.read_u32();
                    ds.depthCompareOp = static_cast<VkCompareOp>(r.read_u32());
                    ds.depthBoundsTestEnable = r.read_u32();
                    ds.stencilTestEnable = r.read_u32();
                    r.read_pod(ds.front);
                    r.read_pod(ds.back);
                    ds.minDepthBounds = r.read_f32();
                    ds.maxDepthBounds = r.read_f32();
                    ci.pDepthStencilState = &ds;
                }

                VkPipelineColorBlendStateCreateInfo cb{};
                std::vector<VkPipelineColorBlendAttachmentState> cbatts;
                if (r.read_u8() != 0) {
                    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                    cb.logicOpEnable = r.read_u32();
                    cb.logicOp = static_cast<VkLogicOp>(r.read_u32());
                    cbatts = r.read_array<VkPipelineColorBlendAttachmentState>();
                    cb.attachmentCount = static_cast<uint32_t>(cbatts.size());
                    cb.pAttachments = cbatts.data();
                    r.read_bytes(cb.blendConstants, sizeof(cb.blendConstants));
                    ci.pColorBlendState = &cb;
                }

                VkPipelineDynamicStateCreateInfo dyn{};
                std::vector<VkDynamicState> dyn_states;
                if (r.read_u8() != 0) {
                    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                    dyn_states = r.read_array<VkDynamicState>();
                    dyn.dynamicStateCount = static_cast<uint32_t>(dyn_states.size());
                    dyn.pDynamicStates = dyn_states.data();
                    ci.pDynamicState = &dyn;
                }

                ci.layout = hd->pipe_layouts[r.read_u64()];
                ci.renderPass = hd->render_passes[r.read_u64()];
                ci.subpass = r.read_u32();

                VkPipeline pipe = VK_NULL_HANDLE;
                res = hd->fn.createGraphicsPipelines(hd->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
                if (res == VK_SUCCESS) hd->pipelines[pipe_id] = pipe;
                else std::fprintf(stderr, "[vk] vkCreateGraphicsPipelines failed: %d\n", res);
                break;
            }
            case VGPU_VK_OP_CREATE_COMPUTE_PIPELINE: {
                uint64_t dev_id = r.read_u64(), pipe_id = r.read_u64();
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }
                VkComputePipelineCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                ci.flags = r.read_u32();
                ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci.stage.module = hd->shader_modules[r.read_u64()];
                std::string name = r.read_string();
                ci.stage.pName = name.c_str();
                ci.layout = hd->pipe_layouts[r.read_u64()];
                VkPipeline pipe = VK_NULL_HANDLE;
                res = hd->fn.createComputePipelines(hd->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
                if (res == VK_SUCCESS) hd->pipelines[pipe_id] = pipe;
                break;
            }
            case VGPU_VK_OP_DESTROY_PIPELINE: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->pipelines.find(id); it != hd->pipelines.end()) {
                        hd->fn.destroyPipeline(hd->device, it->second, nullptr);
                        hd->pipelines.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_FENCE: {
                uint64_t dev_id = r.read_u64(), fid = r.read_u64();
                VkFenceCreateFlags flags = r.read_u32();
                if (auto* hd = get_dev(dev_id)) {
                    VkFenceCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                    ci.flags = flags;
                    VkFence f = VK_NULL_HANDLE;
                    res = hd->fn.createFence(hd->device, &ci, nullptr, &f);
                    if (res == VK_SUCCESS) hd->fences[fid] = f;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_FENCE: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->fences.find(id); it != hd->fences.end()) {
                        hd->fn.destroyFence(hd->device, it->second, nullptr);
                        hd->fences.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_RESET_FENCES: {
                uint64_t dev_id = r.read_u64();
                auto fids = r.read_array<uint64_t>();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkFence> fs;
                    for (uint64_t id : fids) fs.push_back(hd->fences[id]);
                    if (!fs.empty()) res = hd->fn.resetFences(hd->device, static_cast<uint32_t>(fs.size()), fs.data());
                }
                break;
            }
            case VGPU_VK_OP_GET_FENCE_STATUS: {
                uint64_t dev_id = r.read_u64(), fid = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    res = hd->fn.getFenceStatus(hd->device, hd->fences[fid]);
                }
                break;
            }
            case VGPU_VK_OP_WAIT_FOR_FENCES: {
                uint64_t dev_id = r.read_u64();
                auto fids = r.read_array<uint64_t>();
                VkBool32 wait_all = r.read_u32();
                uint64_t timeout = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    std::vector<VkFence> fs;
                    for (uint64_t id : fids) fs.push_back(hd->fences[id]);
                    if (!fs.empty()) {
                        res = hd->fn.waitForFences(hd->device, static_cast<uint32_t>(fs.size()),
                                                   fs.data(), wait_all, timeout);
                    }
                }
                break;
            }
            case VGPU_VK_OP_CREATE_SEMAPHORE: {
                uint64_t dev_id = r.read_u64(), sid = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    VkSemaphoreCreateInfo ci{};
                    ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
                    VkSemaphore s = VK_NULL_HANDLE;
                    res = hd->fn.createSemaphore(hd->device, &ci, nullptr, &s);
                    if (res == VK_SUCCESS) hd->semaphores[sid] = s;
                }
                break;
            }
            case VGPU_VK_OP_DESTROY_SEMAPHORE: {
                uint64_t dev_id = r.read_u64(), id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->semaphores.find(id); it != hd->semaphores.end()) {
                        hd->fn.destroySemaphore(hd->device, it->second, nullptr);
                        hd->semaphores.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_RECORD_CMD_BUFFER: {
                uint64_t dev_id = r.read_u64(), cmd_id = r.read_u64();
                VkCommandBufferUsageFlags uflags = r.read_u32();
                uint32_t stream_len = r.read_u32();
                if (auto* hd = get_dev(dev_id)) {
                    if (stream_len <= r.remaining()) {
                        res = record_command_buffer(*hd, cmd_id, uflags, r.ptr(), stream_len);
                    } else {
                        res = VK_ERROR_UNKNOWN;
                    }
                }
                break;
            }
            case VGPU_VK_OP_FREE_CMD_BUFFER: {
                uint64_t dev_id = r.read_u64(), cmd_id = r.read_u64();
                if (auto* hd = get_dev(dev_id)) {
                    if (auto it = hd->cmd_buffers.find(cmd_id); it != hd->cmd_buffers.end()) {
                        hd->fn.freeCommandBuffers(hd->device, hd->cmd_pool, 1, &it->second);
                        hd->cmd_buffers.erase(it);
                    }
                }
                break;
            }
            case VGPU_VK_OP_QUEUE_SUBMIT: {
                uint64_t dev_id = r.read_u64();
                uint32_t submit_cnt = r.read_u32();
                uint64_t fence_id = r.read_u64();
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                struct SubStore {
                    std::vector<VkSemaphore> waits;
                    std::vector<VkPipelineStageFlags> stages;
                    std::vector<VkCommandBuffer> cbs;
                    std::vector<VkSemaphore> sigs;
                };
                std::vector<SubStore> stores(submit_cnt);
                std::vector<VkSubmitInfo> subs(submit_cnt);
                for (uint32_t i = 0; i < submit_cnt; ++i) {
                    auto wids = r.read_array<uint64_t>();
                    stores[i].stages = r.read_array<VkPipelineStageFlags>();
                    auto cids = r.read_array<uint64_t>();
                    auto sids = r.read_array<uint64_t>();
                    for (uint64_t id : wids) {
                        if (auto it = hd->semaphores.find(id); it != hd->semaphores.end())
                            stores[i].waits.push_back(it->second);
                    }
                    for (uint64_t id : cids) stores[i].cbs.push_back(hd->cmd_buffers[id]);
                    for (uint64_t id : sids) {
                        if (auto it = hd->semaphores.find(id); it != hd->semaphores.end())
                            stores[i].sigs.push_back(it->second);
                    }
                    subs[i].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    subs[i].waitSemaphoreCount = static_cast<uint32_t>(stores[i].waits.size());
                    subs[i].pWaitSemaphores = stores[i].waits.data();
                    subs[i].pWaitDstStageMask = stores[i].stages.data();
                    subs[i].commandBufferCount = static_cast<uint32_t>(stores[i].cbs.size());
                    subs[i].pCommandBuffers = stores[i].cbs.data();
                    subs[i].signalSemaphoreCount = static_cast<uint32_t>(stores[i].sigs.size());
                    subs[i].pSignalSemaphores = stores[i].sigs.data();
                }
                VkFence fence = fence_id ? hd->fences[fence_id] : VK_NULL_HANDLE;
                res = hd->fn.queueSubmit(hd->queue, submit_cnt, subs.data(), fence);
                if (res != VK_SUCCESS) std::fprintf(stderr, "[vk] vkQueueSubmit failed: %d\n", res);
                break;
            }
            case VGPU_VK_OP_PREPARE_PRESENT: {
                uint64_t dev_id = r.read_u64();
                uint64_t img_id = r.read_u64();
                uint64_t host_res_id = r.read_u64();
                auto wids = r.read_array<uint64_t>();
                (void)img_id;
                auto* hd = get_dev(dev_id);
                if (!hd) { res = VK_ERROR_DEVICE_LOST; break; }

                std::vector<VkSemaphore> waits;
                std::vector<VkPipelineStageFlags> stages;
                for (uint64_t id : wids) {
                    if (auto it = hd->semaphores.find(id); it != hd->semaphores.end()) {
                        waits.push_back(it->second);
                        stages.push_back(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
                    }
                }

                if (hd->present_timeline != VK_NULL_HANDLE && hd->present_mtl_event != nullptr) {
                    uint64_t next_val = ++hd->present_timeline_val;
                    VkTimelineSemaphoreSubmitInfo tsi{};
                    tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
                    tsi.signalSemaphoreValueCount = 1;
                    tsi.pSignalSemaphoreValues = &next_val;

                    VkSubmitInfo si{};
                    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.pNext = &tsi;
                    si.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
                    si.pWaitSemaphores = waits.data();
                    si.pWaitDstStageMask = stages.data();
                    si.signalSemaphoreCount = 1;
                    si.pSignalSemaphores = &hd->present_timeline;
                    res = hd->fn.queueSubmit(hd->queue, 1, &si, VK_NULL_HANDLE);
                    if (res == VK_SUCCESS && cbs.update_fence) {
                        cbs.update_fence(cbs.ctx, host_res_id, hd->present_mtl_event, next_val);
                    }
                } else {
                    /* KosmicKrisp path: wait on GPU submit fence so MTLTexture is coherent for CAMetalLayer */
                    hd->fn.resetFences(hd->device, 1, &hd->present_fence);
                    VkSubmitInfo si{};
                    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
                    si.pWaitSemaphores = waits.data();
                    si.pWaitDstStageMask = stages.data();
                    res = hd->fn.queueSubmit(hd->queue, 1, &si, hd->present_fence);
                    if (res == VK_SUCCESS) {
                        hd->fn.waitForFences(hd->device, 1, &hd->present_fence, VK_TRUE, 2000000000ULL);
                    }
                    if (cbs.update_fence) {
                        cbs.update_fence(cbs.ctx, host_res_id, nullptr, 0);
                    }
                }
                break;
            }
            default:
                std::fprintf(stderr, "[vk] unhandled op %u\n", rh.op);
                res = VK_ERROR_FEATURE_NOT_PRESENT;
                break;
        }

        if (sync) {
            send_reply(client_id, rh.op, res, rh.seq, w);
        }
    }
};

extern "C" {

VgpuVkEngine* vgpu_vk_engine_create(
    void* shm_base,
    size_t shm_size,
    const char* icd_path,
    const struct vgpu_vk_engine_callbacks* cbs,
    int verbose) {
    auto* eng = new VgpuVkEngine();
    eng->shm_base = shm_base;
    eng->shm_size = shm_size;
    if (cbs) eng->cbs = *cbs;
    eng->verbose = verbose != 0;

    std::vector<std::pair<std::string, std::string>> candidates;
    if (icd_path && icd_path[0] != '\0') {
        candidates.emplace_back("custom", icd_path);
    } else if (const char* env = std::getenv("VGPU_VK_ICD"); env && env[0] != '\0') {
        candidates.emplace_back("custom-env", env);
    } else {
        candidates.emplace_back("KosmicKrisp",
            "/Applications/UTM.app/Contents/Frameworks/vulkan_kosmickrisp.framework/Versions/A/vulkan_kosmickrisp");
        candidates.emplace_back("KosmicKrisp (Homebrew)",
            "/opt/homebrew/lib/libvulkan_kosmickrisp.dylib");
        candidates.emplace_back("MoltenVK (Homebrew)",
            "/opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib");
        candidates.emplace_back("MoltenVK (UTM)",
            "/Applications/UTM.app/Contents/Frameworks/MoltenVK.framework/Versions/A/MoltenVK");
    }

    for (const auto& [name, path] : candidates) {
        void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
            if (!gipa) gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
            if (gipa) {
                eng->icd_lib = lib;
                eng->backend_name = name;
                eng->inst_fn.getInstanceProcAddr = gipa;
                std::fprintf(stderr, "[vk] loaded host Vulkan ICD: %s (%s)\n", name.c_str(), path.c_str());
                break;
            }
            dlclose(lib);
        }
    }

    if (!eng->icd_lib) {
        std::fprintf(stderr, "[vk] ERROR: no host Vulkan ICD found (tried KosmicKrisp & MoltenVK)\n");
        delete eng;
        return nullptr;
    }

    auto& f = eng->inst_fn;
    f.createInstance = reinterpret_cast<PFN_vkCreateInstance>(f.getInstanceProcAddr(nullptr, "vkCreateInstance"));

    VkApplicationInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "virland-host";
    ai.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    VkResult r = f.createInstance(&ici, nullptr, &eng->instance);
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] vkCreateInstance failed: %d\n", r);
        dlclose(eng->icd_lib);
        delete eng;
        return nullptr;
    }

    auto load_i = [&](const char* name, auto& out) {
        out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(
            f.getInstanceProcAddr(eng->instance, name));
    };
    load_i("vkDestroyInstance", f.destroyInstance);
    load_i("vkEnumeratePhysicalDevices", f.enumeratePhysicalDevices);
    load_i("vkGetPhysicalDeviceProperties", f.getPhysicalDeviceProperties);
    load_i("vkGetPhysicalDeviceFeatures", f.getPhysicalDeviceFeatures);
    load_i("vkGetPhysicalDeviceMemoryProperties", f.getPhysicalDeviceMemoryProperties);
    load_i("vkGetPhysicalDeviceQueueFamilyProperties", f.getPhysicalDeviceQueueFamilyProperties);
    load_i("vkGetPhysicalDeviceFormatProperties", f.getPhysicalDeviceFormatProperties);
    load_i("vkGetPhysicalDeviceImageFormatProperties", f.getPhysicalDeviceImageFormatProperties);
    load_i("vkEnumerateDeviceExtensionProperties", f.enumerateDeviceExtensionProperties);
    load_i("vkCreateDevice", f.createDevice);
    load_i("vkGetDeviceProcAddr", f.getDeviceProcAddr);

    uint32_t pd_cnt = 1;
    f.enumeratePhysicalDevices(eng->instance, &pd_cnt, &eng->phys_dev);
    if (pd_cnt == 0 || eng->phys_dev == VK_NULL_HANDLE) {
        std::fprintf(stderr, "[vk] no Vulkan physical device found\n");
        f.destroyInstance(eng->instance, nullptr);
        dlclose(eng->icd_lib);
        delete eng;
        return nullptr;
    }

    f.getPhysicalDeviceProperties(eng->phys_dev, &eng->phys_props);
    f.getPhysicalDeviceFeatures(eng->phys_dev, &eng->phys_feats);
    f.getPhysicalDeviceMemoryProperties(eng->phys_dev, &eng->phys_mem_props);

    uint32_t qf_cnt = 0;
    f.getPhysicalDeviceQueueFamilyProperties(eng->phys_dev, &qf_cnt, nullptr);
    eng->queue_families.resize(qf_cnt);
    f.getPhysicalDeviceQueueFamilyProperties(eng->phys_dev, &qf_cnt, eng->queue_families.data());

    uint32_t ext_cnt = 0;
    f.enumerateDeviceExtensionProperties(eng->phys_dev, nullptr, &ext_cnt, nullptr);
    std::vector<VkExtensionProperties> exts(ext_cnt);
    f.enumerateDeviceExtensionProperties(eng->phys_dev, nullptr, &ext_cnt, exts.data());
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, "VK_KHR_portability_subset") == 0) eng->has_portability_subset = true;
        if (std::strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME) == 0) eng->has_khr_external_memory = true;
        if (std::strcmp(e.extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) == 0) eng->has_ext_host_memory = true;
        if (std::strcmp(e.extensionName, VK_EXT_EXTERNAL_MEMORY_METAL_EXTENSION_NAME) == 0) eng->has_ext_metal_memory = true;
        if (std::strcmp(e.extensionName, VK_EXT_METAL_OBJECTS_EXTENSION_NAME) == 0) eng->has_ext_metal_objects = true;
        if (std::strcmp(e.extensionName, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME) == 0) eng->has_timeline_semaphore = true;
    }

    /* Quick one-shot probe for host pointer memory type bits */
    {
        HostDevice probe{};
        if (eng->create_host_device(probe) == VK_SUCCESS) {
            eng->probe_host_ptr_mem_type_bits = probe.host_ptr_mem_type_bits;
            eng->destroy_host_device(probe);
        }
    }

    std::fprintf(stderr,
        "[vk] Host Vulkan ready: %s | GPU: %s (Vulkan %u.%u.%u) | ext_host=%d ext_metal_mem=%d ext_metal_obj=%d host_ptr_bits=0x%x\n",
        eng->backend_name.c_str(),
        eng->phys_props.deviceName,
        VK_API_VERSION_MAJOR(eng->phys_props.apiVersion),
        VK_API_VERSION_MINOR(eng->phys_props.apiVersion),
        VK_API_VERSION_PATCH(eng->phys_props.apiVersion),
        eng->has_ext_host_memory ? 1 : 0,
        eng->has_ext_metal_memory ? 1 : 0,
        eng->has_ext_metal_objects ? 1 : 0,
        eng->probe_host_ptr_mem_type_bits);
    return eng;
}

void vgpu_vk_engine_destroy(VgpuVkEngine* eng) {
    if (!eng) return;
    {
        std::lock_guard<std::mutex> lk(eng->mu);
        for (auto& kv : eng->clients) {
            for (auto& dk : kv.second.devices) {
                eng->destroy_host_device(dk.second);
            }
        }
        eng->clients.clear();
    }
    if (eng->instance != VK_NULL_HANDLE && eng->inst_fn.destroyInstance) {
        eng->inst_fn.destroyInstance(eng->instance, nullptr);
    }
    if (eng->icd_lib) dlclose(eng->icd_lib);
    delete eng;
}

const char* vgpu_vk_engine_backend_name(const VgpuVkEngine* eng) {
    return eng ? eng->backend_name.c_str() : "none";
}

void vgpu_vk_engine_client_connect(VgpuVkEngine* eng, uint32_t client_id) {
    if (!eng) return;
    std::lock_guard<std::mutex> lk(eng->mu);
    auto& c = eng->clients[client_id];
    c.id = client_id;
    if (eng->verbose) std::fprintf(stderr, "[vk] client #%u connected\n", client_id);
}

void vgpu_vk_engine_client_disconnect(VgpuVkEngine* eng, uint32_t client_id) {
    if (!eng) return;
    std::lock_guard<std::mutex> lk(eng->mu);
    if (auto it = eng->clients.find(client_id); it != eng->clients.end()) {
        for (auto& dk : it->second.devices) {
            eng->destroy_host_device(dk.second);
        }
        eng->clients.erase(it);
        if (eng->verbose) std::fprintf(stderr, "[vk] client #%u disconnected (cleaned up)\n", client_id);
    }
}

void vgpu_vk_engine_handle_call(VgpuVkEngine* eng, uint32_t client_id,
                                const uint8_t* payload, uint32_t len) {
    if (!eng || !payload || len == 0) return;
    std::lock_guard<std::mutex> lk(eng->mu);
    eng->dispatch_call(client_id, payload, len);
}

} // extern "C"
