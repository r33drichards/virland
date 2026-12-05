#ifndef VGPU_VK_PROTOCOL_H
#define VGPU_VK_PROTOCOL_H

/*
 * Phase 3 Vulkan Remoting Wire Protocol (Guest libvulkan_vgpu.so <-> Host MoltenVK).
 *
 * Transport:
 *   - Encapsulated in VGPU_MSG_VK_CALL / VGPU_MSG_VK_REPLY over the control stream
 *     (multiplexed by vgpu-wayland-proxy via $XDG_RUNTIME_DIR/vgpu-vk.sock).
 *   - Host-visible VkDeviceMemory is backed ZERO-COPY by vgpu_drm DIRECT_SHM
 *     (nvdimm/ivshmem) and imported into MoltenVK via VK_EXT_external_memory_host.
 *   - Swapchain VkImages are associated with vgpu_drm HOST_GPU host_resource_ids,
 *     exported from MoltenVK as id<MTLTexture> via VK_EXT_metal_objects, and
 *     presented directly by WaylandCompositor onto CAMetalLayer with GPU-to-GPU
 *     MTLSharedEvent synchronization.
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VGPU_VK_PROTO_VERSION  1U

/* Request flags */
#define VGPU_VK_FLAG_SYNC      0x00000001U /* Caller awaits VGPU_MSG_VK_REPLY */

struct vgpu_vk_req_header {
    uint32_t op;       /* enum vgpu_vk_op */
    uint32_t flags;    /* VGPU_VK_FLAG_* */
    uint64_t seq;      /* Client-assigned monotonic sequence number */
};

struct vgpu_vk_reply_header {
    uint32_t op;
    int32_t  vk_result; /* VkResult */
    uint64_t seq;
    uint32_t data_len;  /* Payload bytes immediately following this header */
    uint32_t pad;
};

enum vgpu_vk_op {
    /* Physical device queries */
    VGPU_VK_OP_GET_PHYS_INFO             = 1,
    VGPU_VK_OP_GET_FORMAT_PROPS          = 2,
    VGPU_VK_OP_GET_IMAGE_FORMAT_PROPS    = 3,

    /* Device & queue lifecycle */
    VGPU_VK_OP_CREATE_DEVICE             = 10,
    VGPU_VK_OP_DESTROY_DEVICE            = 11,
    VGPU_VK_OP_DEVICE_WAIT_IDLE          = 12,
    VGPU_VK_OP_QUEUE_WAIT_IDLE           = 13,

    /* Memory, buffers, images, views, samplers */
    VGPU_VK_OP_ALLOCATE_MEMORY           = 20,
    VGPU_VK_OP_FREE_MEMORY               = 21,
    VGPU_VK_OP_CREATE_BUFFER             = 22,
    VGPU_VK_OP_DESTROY_BUFFER            = 23,
    VGPU_VK_OP_BIND_BUFFER_MEMORY        = 24,
    VGPU_VK_OP_CREATE_IMAGE              = 25,
    VGPU_VK_OP_DESTROY_IMAGE             = 26,
    VGPU_VK_OP_BIND_IMAGE_MEMORY         = 27,
    VGPU_VK_OP_GET_IMAGE_SUBRESOURCE_LAYOUT = 28,
    VGPU_VK_OP_CREATE_IMAGE_VIEW         = 29,
    VGPU_VK_OP_DESTROY_IMAGE_VIEW        = 30,
    VGPU_VK_OP_CREATE_SAMPLER            = 31,
    VGPU_VK_OP_DESTROY_SAMPLER           = 32,

    /* Shaders, render passes, framebuffers, descriptors, pipelines */
    VGPU_VK_OP_CREATE_SHADER_MODULE      = 40,
    VGPU_VK_OP_DESTROY_SHADER_MODULE     = 41,
    VGPU_VK_OP_CREATE_RENDER_PASS        = 42,
    VGPU_VK_OP_DESTROY_RENDER_PASS       = 43,
    VGPU_VK_OP_CREATE_FRAMEBUFFER        = 44,
    VGPU_VK_OP_DESTROY_FRAMEBUFFER       = 45,
    VGPU_VK_OP_CREATE_DESCRIPTOR_SET_LAYOUT = 46,
    VGPU_VK_OP_DESTROY_DESCRIPTOR_SET_LAYOUT = 47,
    VGPU_VK_OP_CREATE_DESCRIPTOR_POOL    = 48,
    VGPU_VK_OP_DESTROY_DESCRIPTOR_POOL   = 49,
    VGPU_VK_OP_RESET_DESCRIPTOR_POOL     = 50,
    VGPU_VK_OP_ALLOCATE_DESCRIPTOR_SETS  = 51,
    VGPU_VK_OP_FREE_DESCRIPTOR_SETS      = 52,
    VGPU_VK_OP_UPDATE_DESCRIPTOR_SETS    = 53,
    VGPU_VK_OP_CREATE_PIPELINE_LAYOUT    = 54,
    VGPU_VK_OP_DESTROY_PIPELINE_LAYOUT   = 55,
    VGPU_VK_OP_CREATE_GRAPHICS_PIPELINE  = 56,
    VGPU_VK_OP_CREATE_COMPUTE_PIPELINE   = 57,
    VGPU_VK_OP_DESTROY_PIPELINE          = 58,

    /* Synchronization */
    VGPU_VK_OP_CREATE_FENCE              = 60,
    VGPU_VK_OP_DESTROY_FENCE             = 61,
    VGPU_VK_OP_RESET_FENCES              = 62,
    VGPU_VK_OP_GET_FENCE_STATUS          = 63,
    VGPU_VK_OP_WAIT_FOR_FENCES           = 64,
    VGPU_VK_OP_CREATE_SEMAPHORE          = 65,
    VGPU_VK_OP_DESTROY_SEMAPHORE         = 66,

    /* Command buffers, submission, zero-copy WSI present */
    VGPU_VK_OP_RECORD_CMD_BUFFER         = 70,
    VGPU_VK_OP_FREE_CMD_BUFFER           = 71,
    VGPU_VK_OP_QUEUE_SUBMIT              = 72,
    VGPU_VK_OP_PREPARE_PRESENT           = 73,
};

/* Recorded Vulkan command stream opcodes inside VGPU_VK_OP_RECORD_CMD_BUFFER */
enum vgpu_vk_cmd_op {
    VGPU_VK_CMD_BEGIN_RENDER_PASS        = 1,
    VGPU_VK_CMD_NEXT_SUBPASS             = 2,
    VGPU_VK_CMD_END_RENDER_PASS          = 3,
    VGPU_VK_CMD_BIND_PIPELINE            = 4,
    VGPU_VK_CMD_SET_VIEWPORT             = 5,
    VGPU_VK_CMD_SET_SCISSOR              = 6,
    VGPU_VK_CMD_SET_LINE_WIDTH           = 7,
    VGPU_VK_CMD_SET_DEPTH_BIAS           = 8,
    VGPU_VK_CMD_SET_BLEND_CONSTANTS      = 9,
    VGPU_VK_CMD_SET_DEPTH_BOUNDS         = 10,
    VGPU_VK_CMD_SET_STENCIL_COMPARE_MASK = 11,
    VGPU_VK_CMD_SET_STENCIL_WRITE_MASK   = 12,
    VGPU_VK_CMD_SET_STENCIL_REFERENCE    = 13,
    VGPU_VK_CMD_BIND_DESCRIPTOR_SETS     = 14,
    VGPU_VK_CMD_BIND_INDEX_BUFFER        = 15,
    VGPU_VK_CMD_BIND_VERTEX_BUFFERS      = 16,
    VGPU_VK_CMD_PUSH_CONSTANTS           = 17,
    VGPU_VK_CMD_DRAW                     = 18,
    VGPU_VK_CMD_DRAW_INDEXED             = 19,
    VGPU_VK_CMD_DRAW_INDIRECT            = 20,
    VGPU_VK_CMD_DRAW_INDEXED_INDIRECT    = 21,
    VGPU_VK_CMD_DISPATCH                 = 22,
    VGPU_VK_CMD_DISPATCH_INDIRECT        = 23,
    VGPU_VK_CMD_COPY_BUFFER              = 24,
    VGPU_VK_CMD_COPY_IMAGE               = 25,
    VGPU_VK_CMD_BLIT_IMAGE               = 26,
    VGPU_VK_CMD_COPY_BUFFER_TO_IMAGE     = 27,
    VGPU_VK_CMD_COPY_IMAGE_TO_BUFFER     = 28,
    VGPU_VK_CMD_RESOLVE_IMAGE            = 29,
    VGPU_VK_CMD_UPDATE_BUFFER            = 30,
    VGPU_VK_CMD_FILL_BUFFER              = 31,
    VGPU_VK_CMD_CLEAR_COLOR_IMAGE        = 32,
    VGPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE = 33,
    VGPU_VK_CMD_CLEAR_ATTACHMENTS        = 34,
    VGPU_VK_CMD_PIPELINE_BARRIER         = 35,
};

#ifdef __cplusplus
}
#endif

#endif /* VGPU_VK_PROTOCOL_H */
