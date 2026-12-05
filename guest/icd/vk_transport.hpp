#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include <drm/drm.h>

#include "protocol.h"
#include "vk_protocol.h"
#include "vk_stream.hpp"

namespace vgpu_icd {

struct ShmBo {
    uint32_t handle = 0;
    uint64_t shm_offset = 0;
    uint64_t size = 0;
    uint8_t* mapped = nullptr;
};

struct HostGpuBo {
    uint32_t handle = 0;
    uint64_t host_resource_id = 0;
    uint32_t stride = 0;
};

class VgpuClientChannel {
public:
    VgpuClientChannel() = default;
    ~VgpuClientChannel() { close_all(); }

    bool connect_all() {
        if (sock_fd_ >= 0 && drm_fd_ >= 0) return true;
        if (!open_vgpu_drm()) return false;
        if (!connect_vk_socket()) {
            ::close(drm_fd_);
            drm_fd_ = -1;
            return false;
        }
        return true;
    }

    void close_all() {
        if (sock_fd_ >= 0) { ::close(sock_fd_); sock_fd_ = -1; }
        if (drm_fd_ >= 0) { ::close(drm_fd_); drm_fd_ = -1; }
    }

    bool is_connected() const { return sock_fd_ >= 0 && drm_fd_ >= 0; }

    bool alloc_direct_shm(uint64_t size, ShmBo& out) {
        if (drm_fd_ < 0) return false;
        drm_vgpu_create_bo create{};
        create.flags = VGPU_BO_DIRECT_SHM;
        create.size = size;
        if (::ioctl(drm_fd_, DRM_IOCTL_VGPU_CREATE_BO, &create) < 0) return false;

        drm_vgpu_map_offset map_req{};
        map_req.handle = create.handle;
        if (::ioctl(drm_fd_, DRM_IOCTL_VGPU_MAP_OFFSET, &map_req) < 0) {
            drm_gem_close cr{create.handle, 0};
            ::ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &cr);
            return false;
        }

        void* ptr = ::mmap(nullptr, static_cast<size_t>(create.size),
                           PROT_READ | PROT_WRITE, MAP_SHARED,
                           drm_fd_, static_cast<off_t>(map_req.offset));
        if (ptr == MAP_FAILED) {
            drm_gem_close cr{create.handle, 0};
            ::ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &cr);
            return false;
        }

        out.handle = create.handle;
        out.shm_offset = create.shm_offset;
        out.size = create.size;
        out.mapped = static_cast<uint8_t*>(ptr);
        return true;
    }

    void free_direct_shm(ShmBo& bo) {
        if (bo.mapped && bo.mapped != MAP_FAILED) {
            ::munmap(bo.mapped, static_cast<size_t>(bo.size));
            bo.mapped = nullptr;
        }
        if (bo.handle != 0 && drm_fd_ >= 0) {
            drm_gem_close cr{bo.handle, 0};
            ::ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &cr);
            bo.handle = 0;
        }
    }

    bool alloc_host_gpu_bo(uint32_t w, uint32_t h, uint32_t drm_fourcc, HostGpuBo& out, int& out_dmabuf_fd) {
        out_dmabuf_fd = -1;
        if (drm_fd_ < 0) return false;
        drm_vgpu_create_bo create{};
        create.flags = VGPU_BO_HOST_GPU;
        create.width = w;
        create.height = h;
        create.format = drm_fourcc;
        create.stride = w * 4u;
        create.size = static_cast<uint64_t>(create.stride) * h;
        if (::ioctl(drm_fd_, DRM_IOCTL_VGPU_CREATE_BO, &create) < 0) return false;

        drm_prime_handle prime{};
        prime.handle = create.handle;
        prime.flags = DRM_CLOEXEC | DRM_RDWR;
        if (::ioctl(drm_fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) < 0) {
            drm_gem_close cr{create.handle, 0};
            ::ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &cr);
            return false;
        }

        out.handle = create.handle;
        out.host_resource_id = create.host_resource_id;
        out.stride = create.stride;
        out_dmabuf_fd = prime.fd;
        return true;
    }

    void free_host_gpu_bo(HostGpuBo& bo) {
        if (bo.handle != 0 && drm_fd_ >= 0) {
            drm_gem_close cr{bo.handle, 0};
            ::ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &cr);
            bo.handle = 0;
        }
        bo.host_resource_id = 0;
    }

    /* Fire-and-forget async Vulkan RPC */
    bool call_async(uint32_t op, const vgpu::ByteWriter& body) {
        std::lock_guard<std::mutex> lk(rpc_mu_);
        return send_req_locked(op, 0, body);
    }

    /* Synchronous Vulkan RPC awaiting Host reply */
    bool call_sync(uint32_t op, const vgpu::ByteWriter& body,
                   int32_t& out_vk_result, std::vector<uint8_t>& out_reply_body) {
        std::lock_guard<std::mutex> lk(rpc_mu_);
        uint64_t expected_seq = next_seq_ + 1;
        if (!send_req_locked(op, VGPU_VK_FLAG_SYNC, body)) return false;

        uint32_t plen = 0;
        if (!read_all(reinterpret_cast<uint8_t*>(&plen), 4)) return false;
        if (plen < sizeof(vgpu_vk_reply_header) || plen > VGPU_CTRL_MAX_PAYLOAD) return false;

        std::vector<uint8_t> pkt(plen);
        if (!read_all(pkt.data(), plen)) return false;

        vgpu_vk_reply_header rh{};
        std::memcpy(&rh, pkt.data(), sizeof(rh));
        if (rh.seq != expected_seq) {
            std::cerr << "[vgpu-icd] reply seq mismatch: got " << rh.seq
                      << " expected " << expected_seq << "\n";
            return false;
        }
        out_vk_result = rh.vk_result;
        size_t body_len = pkt.size() - sizeof(rh);
        out_reply_body.assign(pkt.data() + sizeof(rh), pkt.data() + sizeof(rh) + body_len);
        return true;
    }

private:
    bool send_req_locked(uint32_t op, uint32_t flags, const vgpu::ByteWriter& body) {
        if (sock_fd_ < 0) return false;
        vgpu_vk_req_header hdr{};
        hdr.op = op;
        hdr.flags = flags;
        hdr.seq = ++next_seq_;

        uint32_t total = static_cast<uint32_t>(sizeof(hdr) + body.size());
        if (!write_all(reinterpret_cast<const uint8_t*>(&total), 4)) return false;
        if (!write_all(reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr))) return false;
        if (body.size() > 0) {
            if (!write_all(body.data().data(), body.size())) return false;
        }
        return true;
    }

    bool write_all(const uint8_t* p, size_t n) {
        size_t sent = 0;
        while (sent < n) {
            ssize_t w = ::send(sock_fd_, p + sent, n - sent, MSG_NOSIGNAL);
            if (w < 0) { if (errno == EINTR) continue; return false; }
            if (w == 0) return false;
            sent += static_cast<size_t>(w);
        }
        return true;
    }

    bool read_all(uint8_t* p, size_t n) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = ::recv(sock_fd_, p + got, n - got, 0);
            if (r < 0) { if (errno == EINTR) continue; return false; }
            if (r == 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }

    bool open_vgpu_drm() {
        DIR* dir = ::opendir("/dev/dri");
        if (!dir) return false;
        std::vector<std::string> cands;
        while (dirent* e = ::readdir(dir)) {
            if (std::strncmp(e->d_name, "renderD", 7) == 0) {
                cands.push_back(std::string("/dev/dri/") + e->d_name);
            }
        }
        ::closedir(dir);

        for (const auto& p : cands) {
            int fd = ::open(p.c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            char name[64] = {};
            drm_version ver{};
            ver.name_len = sizeof(name) - 1;
            ver.name = name;
            if (::ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0 &&
                std::string(name) == VGPU_DRM_DRIVER_NAME) {
                drm_fd_ = fd;
                return true;
            }
            ::close(fd);
        }
        return false;
    }

    bool connect_vk_socket() {
        std::vector<std::string> paths;
        if (const char* env = std::getenv("VGPU_VK_SOCKET"); env && env[0]) {
            paths.emplace_back(env);
        }
        if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && rt[0]) {
            paths.push_back(std::string(rt) + "/" + VGPU_VK_SOCK_NAME);
        }
        paths.push_back(std::string("/tmp/") + VGPU_VK_SOCK_NAME);

        for (const auto& path : paths) {
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) continue;
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            if (path.size() >= sizeof(addr.sun_path)) { ::close(fd); continue; }
            std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
            if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                sock_fd_ = fd;
                return true;
            }
            ::close(fd);
        }
        return false;
    }

    int drm_fd_ = -1;
    int sock_fd_ = -1;
    std::mutex rpc_mu_;
    uint64_t next_seq_ = 0;
};

} // namespace vgpu_icd
