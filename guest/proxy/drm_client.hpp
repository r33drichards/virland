#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <sys/types.h>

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
    // quiet: a dma-buf that is not a vgpu_drm BO is expected (no error log).
    std::optional<ResolvedDmabuf> resolve_dmabuf(int dmabuf_fd, bool quiet = false);

    std::optional<drm_vgpu_get_shm_info> get_shm_info();

    // Blocks in kernel until doorbell_seq > last_seen_seq or timeout_ms expires.
    bool wait_doorbell(drm_vgpu_wait_doorbell& arg);

private:
    static bool is_vgpu_drm_fd(int fd);

    int fd_ = -1;
    std::string path_;
};

// virtio-gpu (virgl) render node: the GL path. Mesa's virgl driver allocates
// window buffers here when the compositor's dma-buf feedback names this node.
// The proxy imports each buffer once to learn its virtio-gpu resource id
// (which the host exports from QEMU), and waits on it before each commit.
struct VirglBo {
    uint32_t handle = 0;
    uint32_t res_id = 0;
};

class VirglClient {
public:
    VirglClient() = default;
    ~VirglClient();

    VirglClient(const VirglClient&) = delete;
    VirglClient& operator=(const VirglClient&) = delete;

    // Opens the first /dev/dri/renderD* whose driver is "virtio_gpu".
    bool open_device();
    bool is_open() const { return fd_ >= 0; }
    const std::string& device_path() const { return path_; }
    dev_t device_id() const { return rdev_; }

    // Imports a dma-buf; nullopt if it is not a virtio-gpu buffer.
    // Does NOT close dmabuf_fd. Release the BO with close_bo().
    std::optional<VirglBo> import(int dmabuf_fd);
    // Waits until the host has finished all rendering queued on the BO.
    bool wait(const VirglBo& bo);
    void close_bo(VirglBo& bo);

private:
    int fd_ = -1;
    std::string path_;
    dev_t rdev_ = 0;
    // PRIME import returns the same GEM handle for the same buffer on one fd,
    // so handles are refcounted: two wl_buffers may share one dma-buf.
    std::mutex refs_mu_;
    std::unordered_map<uint32_t, int> refs_;
};
