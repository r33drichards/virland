#ifndef VGPU_VULKAN_ENGINE_H
#define VGPU_VULKAN_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*vgpu_vk_register_texture_fn)(
    void *ctx,
    uint64_t host_resource_id,
    void *mtl_texture,
    uint32_t width,
    uint32_t height,
    uint32_t drm_format);

typedef void (*vgpu_vk_unregister_texture_fn)(
    void *ctx,
    uint64_t host_resource_id);

typedef void (*vgpu_vk_update_fence_fn)(
    void *ctx,
    uint64_t host_resource_id,
    void *mtl_shared_event,
    uint64_t fence_value);

typedef void (*vgpu_vk_send_reply_fn)(
    void *ctx,
    uint32_t client_id,
    const uint8_t *data,
    uint32_t len);

struct vgpu_vk_engine_callbacks {
    void *ctx;
    vgpu_vk_register_texture_fn   register_texture;
    vgpu_vk_unregister_texture_fn unregister_texture;
    vgpu_vk_update_fence_fn       update_fence;
    vgpu_vk_send_reply_fn         send_reply;
};

typedef struct VgpuVkEngine VgpuVkEngine;

/*
 * Creates the Host Vulkan GPU Engine.
 * icd_path: optional explicit path to host Vulkan ICD dylib/framework.
 *           If NULL/empty, prefers KosmicKrisp (Vulkan 1.4 on Metal) and falls
 *           back to MoltenVK.
 */
VgpuVkEngine *vgpu_vk_engine_create(
    void *shm_base,
    size_t shm_size,
    const char *icd_path,
    const struct vgpu_vk_engine_callbacks *cbs,
    int verbose);

void vgpu_vk_engine_destroy(VgpuVkEngine *engine);

const char *vgpu_vk_engine_backend_name(const VgpuVkEngine *engine);

void vgpu_vk_engine_client_connect(VgpuVkEngine *engine, uint32_t client_id);
void vgpu_vk_engine_client_disconnect(VgpuVkEngine *engine, uint32_t client_id);
void vgpu_vk_engine_handle_call(VgpuVkEngine *engine,
                                uint32_t client_id,
                                const uint8_t *payload,
                                uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* VGPU_VULKAN_ENGINE_H */
