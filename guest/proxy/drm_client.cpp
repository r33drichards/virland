#include "drm_client.hpp"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <drm/virtgpu_drm.h>
#include <fcntl.h>
#include <iostream>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

DrmClient::~DrmClient() {
    close_device();
}

void DrmClient::close_device() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    path_.clear();
}

bool DrmClient::is_vgpu_drm_fd(int fd) {
    char name[64] = {};
    drm_version ver{};
    ver.name_len = sizeof(name) - 1;
    ver.name = name;
    if (::ioctl(fd, DRM_IOCTL_VERSION, &ver) < 0) {
        return false;
    }
    return std::string(name) == VGPU_DRM_DRIVER_NAME;
}

bool DrmClient::open_device(const std::string& device_path) {
    close_device();

    if (!device_path.empty()) {
        int fd = ::open(device_path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            std::cerr << "[drm] failed to open " << device_path << ": "
                      << std::strerror(errno) << "\n";
            return false;
        }
        fd_ = fd;
        path_ = device_path;
        std::cerr << "[drm] opened " << path_ << "\n";
        return true;
    }

    // Scan /dev/dri/renderD*
    DIR* dir = ::opendir("/dev/dri");
    if (!dir) {
        std::cerr << "[drm] failed to open /dev/dri: " << std::strerror(errno) << "\n";
        return false;
    }

    std::vector<std::string> candidates;
    while (dirent* ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "renderD", 7) == 0) {
            candidates.push_back(std::string("/dev/dri/") + ent->d_name);
        }
    }
    ::closedir(dir);

    for (const auto& cand : candidates) {
        int fd = ::open(cand.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (is_vgpu_drm_fd(fd)) {
            fd_ = fd;
            path_ = cand;
            std::cerr << "[drm] discovered vgpu_drm render node at " << path_ << "\n";
            return true;
        }
        ::close(fd);
    }

    std::cerr << "[drm] could not find a " << VGPU_DRM_DRIVER_NAME
              << " render node under /dev/dri/renderD*\n";
    return false;
}

std::optional<DirectShmSlot> DrmClient::alloc_direct_shm(uint64_t size) {
    if (fd_ < 0 || size == 0) return std::nullopt;

    drm_vgpu_create_bo create{};
    create.flags = VGPU_BO_DIRECT_SHM;
    create.size = size;
    if (::ioctl(fd_, DRM_IOCTL_VGPU_CREATE_BO, &create) < 0) {
        std::cerr << "[drm] DRM_IOCTL_VGPU_CREATE_BO(DIRECT_SHM, " << size
                  << ") failed: " << std::strerror(errno) << "\n";
        return std::nullopt;
    }

    drm_vgpu_map_offset map_req{};
    map_req.handle = create.handle;
    if (::ioctl(fd_, DRM_IOCTL_VGPU_MAP_OFFSET, &map_req) < 0) {
        std::cerr << "[drm] DRM_IOCTL_VGPU_MAP_OFFSET failed: "
                  << std::strerror(errno) << "\n";
        drm_gem_close close_req{create.handle, 0};
        ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);
        return std::nullopt;
    }

    void* ptr = ::mmap(nullptr, static_cast<size_t>(create.size),
                       PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd_, static_cast<off_t>(map_req.offset));
    if (ptr == MAP_FAILED) {
        std::cerr << "[drm] mmap(DIRECT_SHM) failed: " << std::strerror(errno) << "\n";
        drm_gem_close close_req{create.handle, 0};
        ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);
        return std::nullopt;
    }

    DirectShmSlot slot{};
    slot.handle = create.handle;
    slot.shm_offset = create.shm_offset;
    slot.size = create.size;
    slot.mapped = static_cast<uint8_t*>(ptr);
    return slot;
}

void DrmClient::free_direct_shm(DirectShmSlot& slot) {
    if (slot.mapped && slot.mapped != MAP_FAILED) {
        ::munmap(slot.mapped, static_cast<size_t>(slot.size));
        slot.mapped = nullptr;
    }
    if (slot.handle != 0 && fd_ >= 0) {
        drm_gem_close close_req{slot.handle, 0};
        ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);
        slot.handle = 0;
    }
    slot.shm_offset = 0;
    slot.size = 0;
}

std::optional<ResolvedDmabuf> DrmClient::resolve_dmabuf(int dmabuf_fd, bool quiet) {
    if (fd_ < 0 || dmabuf_fd < 0) return std::nullopt;

    drm_prime_handle prime{};
    prime.fd = dmabuf_fd;
    if (::ioctl(fd_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
        if (!quiet) std::cerr << "[drm] DRM_IOCTL_PRIME_FD_TO_HANDLE failed: "
                  << std::strerror(errno) << "\n";
        return std::nullopt;
    }

    drm_vgpu_get_info info{};
    info.handle = prime.handle;
    int ret = ::ioctl(fd_, DRM_IOCTL_VGPU_GET_INFO, &info);

    drm_gem_close close_req{prime.handle, 0};
    ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);

    if (ret < 0) {
        std::cerr << "[drm] DRM_IOCTL_VGPU_GET_INFO failed: "
                  << std::strerror(errno) << "\n";
        return std::nullopt;
    }

    ResolvedDmabuf out{};
    out.flags = info.flags;
    out.host_resource_id = info.host_resource_id;
    out.shm_offset = info.shm_offset;
    out.size = info.size;
    out.width = info.width;
    out.height = info.height;
    out.format = info.format;
    out.stride = info.stride;
    return out;
}

std::optional<drm_vgpu_get_shm_info> DrmClient::get_shm_info() {
    if (fd_ < 0) return std::nullopt;
    drm_vgpu_get_shm_info info{};
    if (::ioctl(fd_, DRM_IOCTL_VGPU_GET_SHM_INFO, &info) < 0) {
        return std::nullopt;
    }
    return info;
}

bool DrmClient::wait_doorbell(drm_vgpu_wait_doorbell& arg) {
    if (fd_ < 0) return false;
    return ::ioctl(fd_, DRM_IOCTL_VGPU_WAIT_DOORBELL, &arg) == 0;
}

// ---------------------------------------------------------------------------
// VirglClient

VirglClient::~VirglClient() {
    if (fd_ >= 0) ::close(fd_);
}

bool VirglClient::open_device() {
    DIR* dir = ::opendir("/dev/dri");
    if (!dir) return false;
    std::vector<std::string> candidates;
    while (dirent* ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "renderD", 7) == 0) {
            candidates.push_back(std::string("/dev/dri/") + ent->d_name);
        }
    }
    ::closedir(dir);

    for (const auto& cand : candidates) {
        int fd = ::open(cand.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char name[64] = {};
        drm_version ver{};
        ver.name_len = sizeof(name) - 1;
        ver.name = name;
        struct stat st{};
        if (::ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0 &&
            std::string(name) == "virtio_gpu" && ::fstat(fd, &st) == 0) {
            fd_ = fd;
            path_ = cand;
            rdev_ = st.st_rdev;
            std::cerr << "[virgl] virtio-gpu render node at " << path_ << "\n";
            return true;
        }
        ::close(fd);
    }
    return false;
}

std::optional<VirglBo> VirglClient::import(int dmabuf_fd) {
    if (fd_ < 0 || dmabuf_fd < 0) return std::nullopt;
    drm_prime_handle prime{};
    prime.fd = dmabuf_fd;
    if (::ioctl(fd_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
        return std::nullopt;
    }
    drm_virtgpu_resource_info info{};
    info.bo_handle = prime.handle;
    if (::ioctl(fd_, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) < 0 || info.res_handle == 0) {
        std::cerr << "[virgl] RESOURCE_INFO failed: " << std::strerror(errno) << "\n";
        drm_gem_close close_req{prime.handle, 0};
        ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);
        return std::nullopt;
    }
    {
        std::lock_guard<std::mutex> lk(refs_mu_);
        refs_[prime.handle]++;
    }
    return VirglBo{prime.handle, info.res_handle};
}

bool VirglClient::wait(const VirglBo& bo) {
    if (fd_ < 0 || bo.handle == 0) return false;
    drm_virtgpu_3d_wait w{};
    w.handle = bo.handle;
    while (::ioctl(fd_, DRM_IOCTL_VIRTGPU_WAIT, &w) < 0) {
        if (errno != EINTR && errno != EAGAIN) return false;
    }
    return true;
}

void VirglClient::close_bo(VirglBo& bo) {
    bool last = false;
    if (bo.handle != 0) {
        std::lock_guard<std::mutex> lk(refs_mu_);
        auto it = refs_.find(bo.handle);
        last = it == refs_.end() || --it->second <= 0;
        if (it != refs_.end() && it->second <= 0) refs_.erase(it);
    }
    if (fd_ >= 0 && bo.handle != 0 && last) {
        drm_gem_close close_req{bo.handle, 0};
        ::ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &close_req);
    }
    bo = VirglBo{};
}
