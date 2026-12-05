#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "protocol.h"

struct DirectShmSlot {
    uint32_t handle = 0;
    uint64_t shm_offset = 0;
    uint64_t size = 0;
    uint8_t* mapped = nullptr;
};

struct ResolvedDmabuf {
    uint32_t flags = 0;
    uint64_t host_resource_id = 0;
    uint64_t shm_offset = 0;
    uint64_t size = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint32_t stride = 0;
};

class DrmClient {
public:
    DrmClient() = default;
    ~DrmClient();

    DrmClient(const DrmClient&) = delete;
    DrmClient& operator=(const DrmClient&) = delete;

    // If device_path is empty, auto-discovers /dev/dri/renderD* with driver "vgpu_drm".
    bool open_device(const std::string& device_path = "");
    void close_device();
    bool is_open() const { return fd_ >= 0; }
    const std::string& device_path() const { return path_; }

    std::optional<DirectShmSlot> alloc_direct_shm(uint64_t size);
    void free_direct_shm(DirectShmSlot& slot);

    // Resolves a dma-buf FD via PRIME_FD_TO_HANDLE + DRM_IOCTL_VGPU_GET_INFO.
    // Does NOT close dmabuf_fd (caller manages FD ownership).
    std::optional<ResolvedDmabuf> resolve_dmabuf(int dmabuf_fd);

    std::optional<drm_vgpu_get_shm_info> get_shm_info();

    // Blocks in kernel until doorbell_seq > last_seen_seq or timeout_ms expires.
    bool wait_doorbell(drm_vgpu_wait_doorbell& arg);

private:
    static bool is_vgpu_drm_fd(int fd);

    int fd_ = -1;
    std::string path_;
};
