#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "drm_client.hpp"
#include "protocol.h"
#include "transport.hpp"

namespace {

std::atomic<bool> g_running{true};
bool g_verbose = false;

void handle_signal(int) {
    g_running.store(false);
}

inline uint32_t read_u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int32_t read_i32(const uint8_t* p) {
    int32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline size_t align4(size_t n) {
    return (n + 3u) & ~size_t(3u);
}

enum class ObjType {
    Unknown = 0,
    Display,
    Registry,
    Compositor,
    Surface,
    Shm,
    ShmPool,
    ShmBuffer,
    LinuxDmabuf,
    DmabufParams,
    DmabufBuffer,
    DmabufFeedback,
    Seat,
    Keyboard,
};

struct DamageRect {
    int32_t x, y, w, h;
    bool buffer_coords = false;
};

struct ShmPool {
    DrmClient* drm = nullptr;
    int client_fd = -1;
    uint8_t* client_map = nullptr;
    size_t client_size = 0;
    DirectShmSlot slot{};

    ~ShmPool() {
        if (client_map && client_map != MAP_FAILED) {
            ::munmap(client_map, client_size);
        }
        if (client_fd >= 0) {
            ::close(client_fd);
        }
        if (drm && slot.handle != 0) {
            drm->free_direct_shm(slot);
        }
    }
};

struct PixelRect {
    int32_t x0, y0, x1, y1;
};

struct CommitDamageRecord {
    uint64_t gen = 0;
    bool full = false;
    std::vector<PixelRect> rects;
};

struct ShmBuffer {
    std::shared_ptr<ShmPool> pool;
    int32_t offset = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride = 0;
    uint32_t format = 0;
    uint32_t synced_surface_id = 0;
    uint64_t synced_gen = 0;
};

struct SurfaceState {
    uint32_t pending_buffer_id = 0;
    bool has_pending_attach = false;
    uint32_t current_buffer_id = 0;
    int32_t buffer_scale = 1;
    int32_t last_buf_w = 0;
    int32_t last_buf_h = 0;
    uint64_t commit_gen = 0;
    std::vector<DamageRect> pending_damage;
    std::deque<CommitDamageRecord> damage_history;
    /* Keep the two most recently committed SHM pools alive while Host Metal presents them */
    std::shared_ptr<ShmPool> active_pool;
    std::shared_ptr<ShmPool> prev_pool;
};

struct OobEntry {
    uint32_t type = VGPU_OOB_NONE;
    std::vector<uint8_t> payload;
};

// A virtio-gpu (virgl) buffer imported by the proxy: kept open while the
// client's params/wl_buffer exist, so the proxy can wait on it at commit.
struct VirglBuffer {
    VirglClient* virgl = nullptr;
    VirglBo bo{};
    ~VirglBuffer() {
        if (virgl) virgl->close_bo(bo);
    }
};

struct VkClientState {
    uint32_t id = 0;
    int fd = -1;
    std::mutex send_mu;
    std::vector<uint8_t> rx_bytes;

    VkClientState(uint32_t cid, int sock_fd) : id(cid), fd(sock_fd) {}
    ~VkClientState() {
        if (fd >= 0) { ::close(fd); fd = -1; }
    }
};

struct ClientState {
    uint32_t id = 0;
    int fd = -1;
    std::mutex send_mu;

    std::vector<uint8_t> rx_bytes;
    std::deque<int> rx_fds;

    // Guards the object tracking below: the client thread and the host
    // reader thread (inspect_host_events) both update it.
    std::mutex state_mu;

    std::unordered_map<uint32_t, ObjType> obj_types;
    std::unordered_map<uint32_t, std::shared_ptr<ShmPool>> shm_pools;
    std::unordered_map<uint32_t, ShmBuffer> shm_buffers;
    std::unordered_set<uint32_t> dmabuf_buffers;
    std::unordered_map<uint32_t, SurfaceState> surfaces;
    // virgl buffers: params id -> buffer while being built, params id ->
    // buffer while a create() awaits the host's created/failed, wl_buffer id
    // -> buffer once created.
    std::unordered_map<uint32_t, std::shared_ptr<VirglBuffer>> virgl_params;
    std::unordered_map<uint32_t, std::shared_ptr<VirglBuffer>> virgl_creating;
    std::unordered_map<uint32_t, std::shared_ptr<VirglBuffer>> virgl_buffers;

    ClientState(uint32_t cid, int sock_fd) : id(cid), fd(sock_fd) {
        obj_types[1] = ObjType::Display;
    }

    ~ClientState() {
        for (int f : rx_fds) {
            if (f >= 0) ::close(f);
        }
        rx_fds.clear();
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

class WaylandProxy {
public:
    WaylandProxy(DrmClient& drm, VirglClient& virgl, ControlTransport& transport)
        : drm_(drm), virgl_(virgl), transport_(transport) {}

    void flush_gpu_doorbell_if_needed() {
        auto info = drm_.get_shm_info();
        if (!info.has_value()) return;

        std::lock_guard<std::mutex> lk(doorbell_mu_);
        if (info->cmd_head > last_notified_head_) {
            vgpu_msg_gpu_doorbell msg{};
            msg.cmd_head = info->cmd_head;
            msg.latest_fence = 0;
            if (transport_.send_frame(VGPU_MSG_GPU_DOORBELL, 0, &msg, sizeof(msg))) {
                last_notified_head_ = info->cmd_head;
                if (g_verbose) {
                    std::cerr << "[proxy] sent GPU_DOORBELL head=" << msg.cmd_head << "\n";
                }
            }
        }
    }

    void doorbell_thread_main() {
        uint64_t seen_seq = 0;
        if (auto info = drm_.get_shm_info()) {
            seen_seq = info->doorbell_seq;
        }
        while (g_running.load() && transport_.is_open()) {
            drm_vgpu_wait_doorbell wait_arg{};
            wait_arg.last_seen_seq = seen_seq;
            wait_arg.timeout_ms = 250;
            if (!drm_.wait_doorbell(wait_arg)) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            if (wait_arg.timed_out) {
                flush_gpu_doorbell_if_needed();
                continue;
            }
            seen_seq = wait_arg.last_seen_seq;
            std::lock_guard<std::mutex> lk(doorbell_mu_);
            if (wait_arg.cmd_head > last_notified_head_) {
                vgpu_msg_gpu_doorbell msg{};
                msg.cmd_head = wait_arg.cmd_head;
                msg.latest_fence = wait_arg.latest_fence;
                if (transport_.send_frame(VGPU_MSG_GPU_DOORBELL, 0, &msg, sizeof(msg))) {
                    last_notified_head_ = wait_arg.cmd_head;
                    if (g_verbose) {
                        std::cerr << "[proxy] doorbell woken: head=" << msg.cmd_head
                                  << " fence=" << msg.latest_fence << "\n";
                    }
                }
            }
        }
    }

    void host_reader_main() {
        vgpu_ctrl_header hdr{};
        std::vector<uint8_t> payload;
        while (g_running.load() && transport_.recv_frame(hdr, payload)) {
            switch (hdr.type) {
                case VGPU_MSG_HELLO:
                    std::cerr << "[proxy] host handshake received\n";
                    break;
                case VGPU_MSG_GPU_FENCE_COMPLETE:
                    if (payload.size() >= sizeof(vgpu_msg_fence_complete) && g_verbose) {
                        vgpu_msg_fence_complete fc{};
                        std::memcpy(&fc, payload.data(), sizeof(fc));
                        std::cerr << "[proxy] GPU fence complete: fence=" << fc.fence_id
                                  << " res=" << fc.host_resource_id << "\n";
                    }
                    break;
                case VGPU_MSG_WAYLAND_WIRE:
                    handle_host_wayland_wire(hdr.client_id, payload);
                    break;
                case VGPU_MSG_CLIENT_DISCONNECT:
                    disconnect_client(hdr.client_id, false);
                    break;
                case VGPU_MSG_VK_REPLY:
                    handle_host_vk_reply(hdr.client_id, payload);
                    break;
                default:
                    std::cerr << "[proxy] unknown host msg type=" << hdr.type << "\n";
                    break;
            }
        }
        std::cerr << "[proxy] host control stream closed\n";
        g_running.store(false);
    }

    std::shared_ptr<ClientState> add_client(int fd) {
        uint32_t cid = next_client_id_.fetch_add(1);
        auto client = std::make_shared<ClientState>(cid, fd);
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            clients_[cid] = client;
        }
        std::cerr << "[proxy] client #" << cid << " connected\n";
        transport_.send_frame(VGPU_MSG_CLIENT_CONNECT, cid, nullptr, 0);
        return client;
    }

    void disconnect_client(uint32_t cid, bool notify_host) {
        std::shared_ptr<ClientState> removed;
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            auto it = clients_.find(cid);
            if (it != clients_.end()) {
                removed = it->second;
                clients_.erase(it);
            }
        }
        if (removed) {
            std::cerr << "[proxy] client #" << cid << " disconnected\n";
            if (notify_host) {
                transport_.send_frame(VGPU_MSG_CLIENT_DISCONNECT, cid, nullptr, 0);
            }
        }
    }

    std::vector<std::shared_ptr<ClientState>> snapshot_clients() {
        std::lock_guard<std::mutex> lk(clients_mu_);
        std::vector<std::shared_ptr<ClientState>> out;
        out.reserve(clients_.size());
        for (auto& kv : clients_) {
            out.push_back(kv.second);
        }
        return out;
    }

    std::shared_ptr<VkClientState> add_vk_client(int fd) {
        uint32_t cid = next_vk_client_id_.fetch_add(1);
        auto vc = std::make_shared<VkClientState>(cid, fd);
        {
            std::lock_guard<std::mutex> lk(vk_clients_mu_);
            vk_clients_[cid] = vc;
        }
        std::cerr << "[proxy] vk client #" << cid << " connected\n";
        transport_.send_frame(VGPU_MSG_VK_CONNECT, cid, nullptr, 0);
        return vc;
    }

    void disconnect_vk_client(uint32_t cid) {
        std::shared_ptr<VkClientState> removed;
        {
            std::lock_guard<std::mutex> lk(vk_clients_mu_);
            auto it = vk_clients_.find(cid);
            if (it != vk_clients_.end()) {
                removed = it->second;
                vk_clients_.erase(it);
            }
        }
        if (removed) {
            std::cerr << "[proxy] vk client #" << cid << " disconnected\n";
            transport_.send_frame(VGPU_MSG_VK_DISCONNECT, cid, nullptr, 0);
        }
    }

    std::vector<std::shared_ptr<VkClientState>> snapshot_vk_clients() {
        std::lock_guard<std::mutex> lk(vk_clients_mu_);
        std::vector<std::shared_ptr<VkClientState>> out;
        out.reserve(vk_clients_.size());
        for (auto& kv : vk_clients_) out.push_back(kv.second);
        return out;
    }

    bool handle_vk_client_readable(const std::shared_ptr<VkClientState>& vc) {
        uint8_t buf[65536];
        ssize_t n = ::read(vc->fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return true;
            return false;
        }
        if (n == 0) return false;

        vc->rx_bytes.insert(vc->rx_bytes.end(), buf, buf + n);
        size_t off = 0;
        while (vc->rx_bytes.size() - off >= 4) {
            uint32_t plen = read_u32(vc->rx_bytes.data() + off);
            if (plen > VGPU_CTRL_MAX_PAYLOAD) return false;
            if (vc->rx_bytes.size() - off < 4 + plen) break;
            if (!transport_.send_frame(VGPU_MSG_VK_CALL, vc->id,
                                       vc->rx_bytes.data() + off + 4, plen)) {
                return false;
            }
            off += 4 + plen;
        }
        if (off > 0) {
            vc->rx_bytes.erase(vc->rx_bytes.begin(),
                               vc->rx_bytes.begin() + static_cast<std::ptrdiff_t>(off));
        }
        return true;
    }

    void handle_host_vk_reply(uint32_t client_id, const std::vector<uint8_t>& payload) {
        std::shared_ptr<VkClientState> vc;
        {
            std::lock_guard<std::mutex> lk(vk_clients_mu_);
            auto it = vk_clients_.find(client_id);
            if (it == vk_clients_.end()) return;
            vc = it->second;
        }
        std::lock_guard<std::mutex> slk(vc->send_mu);
        uint32_t plen = static_cast<uint32_t>(payload.size());
        auto write_full = [&](const uint8_t* d, size_t len) -> bool {
            size_t sent = 0;
            while (sent < len) {
                ssize_t w = ::send(vc->fd, d + sent, len - sent, MSG_NOSIGNAL);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (w == 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };
        if (write_full(reinterpret_cast<const uint8_t*>(&plen), 4) && plen > 0) {
            write_full(payload.data(), plen);
        }
    }

    bool handle_client_readable(const std::shared_ptr<ClientState>& client) {
        uint8_t buf[16384];
        union {
            char buf[CMSG_SPACE(sizeof(int) * 32)];
            cmsghdr align;
        } ctrl{};

        iovec iov{};
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);

        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrl.buf;
        msg.msg_controllen = sizeof(ctrl.buf);

        ssize_t n = ::recvmsg(client->fd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return true;
            return false;
        }
        if (n == 0) {
            return false;
        }

        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                size_t fd_count = data_len / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                for (size_t i = 0; i < fd_count; ++i) {
                    client->rx_fds.push_back(fds[i]);
                }
            }
        }

        client->rx_bytes.insert(client->rx_bytes.end(), buf, buf + n);
        return process_client_messages(*client);
    }

private:
    static void copy_pixel_rect(const ShmBuffer& buf, const uint8_t* src_base, uint8_t* dst_base,
                                const PixelRect& pr, int32_t bpp) {
        int32_t x0 = std::clamp(pr.x0, 0, buf.width);
        int32_t y0 = std::clamp(pr.y0, 0, buf.height);
        int32_t x1 = std::clamp(pr.x1, 0, buf.width);
        int32_t y1 = std::clamp(pr.y1, 0, buf.height);
        if (x1 <= x0 || y1 <= y0) return;

        if (x0 == 0 && x1 == buf.width) {
            size_t off = static_cast<size_t>(y0) * static_cast<size_t>(buf.stride);
            size_t len = static_cast<size_t>(y1 - y0) * static_cast<size_t>(buf.stride);
            std::memcpy(dst_base + off, src_base + off, len);
        } else {
            size_t row_off = static_cast<size_t>(x0) * static_cast<size_t>(bpp);
            size_t row_len = static_cast<size_t>(x1 - x0) * static_cast<size_t>(bpp);
            for (int32_t y = y0; y < y1; ++y) {
                size_t line = static_cast<size_t>(y) * static_cast<size_t>(buf.stride) + row_off;
                std::memcpy(dst_base + line, src_base + line, row_len);
            }
        }
    }

    static void sync_shm_buffer(uint32_t surf_id, SurfaceState& surf, ShmBuffer& buf) {
        if (!buf.pool || !buf.pool->client_map || !buf.pool->slot.mapped) return;
        if (buf.width <= 0 || buf.height <= 0 || buf.stride <= 0 || buf.offset < 0) return;

        size_t buf_end = static_cast<size_t>(buf.offset) +
                         static_cast<size_t>(buf.stride) * static_cast<size_t>(buf.height);
        if (buf_end > buf.pool->client_size || buf_end > buf.pool->slot.size) {
            return;
        }

        const uint8_t* src_base = buf.pool->client_map + buf.offset;
        uint8_t* dst_base = buf.pool->slot.mapped + buf.offset;

        /* Convert pending damage into clamped buffer-pixel rects */
        int64_t sc = std::max<int64_t>(1, surf.buffer_scale);
        std::vector<PixelRect> cur_rects;
        bool cur_full = surf.pending_damage.empty();
        if (!cur_full) {
            cur_rects.reserve(surf.pending_damage.size());
            for (const auto& r : surf.pending_damage) {
                int64_t rx0 = r.buffer_coords ? int64_t(r.x) : int64_t(r.x) * sc;
                int64_t ry0 = r.buffer_coords ? int64_t(r.y) : int64_t(r.y) * sc;
                int64_t rw  = r.buffer_coords ? int64_t(r.w) : int64_t(r.w) * sc;
                int64_t rh  = r.buffer_coords ? int64_t(r.h) : int64_t(r.h) * sc;
                int32_t x0 = static_cast<int32_t>(std::clamp<int64_t>(rx0, 0, buf.width));
                int32_t y0 = static_cast<int32_t>(std::clamp<int64_t>(ry0, 0, buf.height));
                int32_t x1 = static_cast<int32_t>(std::clamp<int64_t>(rx0 + rw, 0, buf.width));
                int32_t y1 = static_cast<int32_t>(std::clamp<int64_t>(ry0 + rh, 0, buf.height));
                if (x1 <= x0 || y1 <= y0) continue;
                if (x0 == 0 && y0 == 0 && x1 == buf.width && y1 == buf.height) {
                    cur_full = true;
                    break;
                }
                cur_rects.push_back({x0, y0, x1, y1});
            }
        }

        uint64_t next_gen = surf.commit_gen + 1;
        bool size_changed = (surf.last_buf_w != buf.width || surf.last_buf_h != buf.height);
        if (size_changed) {
            surf.damage_history.clear();
            surf.last_buf_w = buf.width;
            surf.last_buf_h = buf.height;
        }

        /* Wayland wl_surface.damage is relative to the surface's previous commit, NOT this
         * specific wl_buffer's previous contents. For double/triple-buffered SHM clients
         * (like Chromium), we must copy the union of all damage rects committed to this
         * surface since this wl_buffer was last synced (buf.synced_gen, next_gen]. */
        bool need_full = cur_full || size_changed ||
                         buf.synced_gen == 0 || buf.synced_surface_id != surf_id;

        std::vector<PixelRect> to_copy;
        if (!need_full) {
            if (buf.synced_gen < surf.commit_gen) {
                if (surf.damage_history.empty() ||
                    surf.damage_history.front().gen > buf.synced_gen + 1) {
                    need_full = true;
                } else {
                    for (const auto& rec : surf.damage_history) {
                        if (rec.gen <= buf.synced_gen) continue;
                        if (rec.full) {
                            need_full = true;
                            break;
                        }
                        to_copy.insert(to_copy.end(), rec.rects.begin(), rec.rects.end());
                    }
                }
            }
            if (!need_full) {
                to_copy.insert(to_copy.end(), cur_rects.begin(), cur_rects.end());
            }
        }

        if (need_full) {
            std::memcpy(dst_base, src_base,
                        static_cast<size_t>(buf.stride) * static_cast<size_t>(buf.height));
        } else if (!to_copy.empty()) {
            int32_t bpp = buf.stride / std::max(1, buf.width);
            if (bpp <= 0) bpp = 4;
            for (const auto& pr : to_copy) {
                copy_pixel_rect(buf, src_base, dst_base, pr, bpp);
            }
        }

        buf.synced_surface_id = surf_id;
        buf.synced_gen = next_gen;
        surf.commit_gen = next_gen;

        CommitDamageRecord rec{};
        rec.gen = next_gen;
        rec.full = cur_full || size_changed;
        if (!rec.full) rec.rects = std::move(cur_rects);
        surf.damage_history.push_back(std::move(rec));
        while (surf.damage_history.size() > 16) {
            surf.damage_history.pop_front();
        }

        if (surf.active_pool != buf.pool) {
            surf.prev_pool = surf.active_pool;
            surf.active_pool = buf.pool;
        }

        /* Release barrier ensures ivshmem pixel writes are visible to Host before commit */
        std::atomic_thread_fence(std::memory_order_release);
    }

    bool send_wire_packet(uint32_t client_id,
                          const uint8_t* wire_data, size_t wire_len,
                          const std::vector<OobEntry>& oobs) {
        size_t total_len = sizeof(vgpu_wl_wire_header) + wire_len;
        for (const auto& o : oobs) {
            total_len += sizeof(vgpu_oob_header) + o.payload.size();
        }
        std::vector<uint8_t> pkt(total_len);
        size_t pos = 0;

        vgpu_wl_wire_header wh{};
        wh.wire_len = static_cast<uint32_t>(wire_len);
        wh.oob_count = static_cast<uint32_t>(oobs.size());
        std::memcpy(pkt.data() + pos, &wh, sizeof(wh));
        pos += sizeof(wh);

        if (wire_len > 0) {
            std::memcpy(pkt.data() + pos, wire_data, wire_len);
            pos += wire_len;
        }

        for (const auto& o : oobs) {
            vgpu_oob_header oh{};
            oh.type = o.type;
            oh.length = static_cast<uint32_t>(o.payload.size());
            std::memcpy(pkt.data() + pos, &oh, sizeof(oh));
            pos += sizeof(oh);
            if (!o.payload.empty()) {
                std::memcpy(pkt.data() + pos, o.payload.data(), o.payload.size());
                pos += o.payload.size();
            }
        }

        return transport_.send_frame(VGPU_MSG_WAYLAND_WIRE, client_id,
                                     pkt.data(), static_cast<uint32_t>(pkt.size()));
    }

    bool process_client_messages(ClientState& c) {
        std::lock_guard<std::mutex> state_lk(c.state_mu);
        size_t offset = 0;
        std::vector<uint8_t> batch_wire;
        std::vector<OobEntry> batch_oobs;

        auto flush_batch = [&]() -> bool {
            if (batch_wire.empty() && batch_oobs.empty()) return true;
            bool ok = send_wire_packet(c.id, batch_wire.data(), batch_wire.size(), batch_oobs);
            batch_wire.clear();
            batch_oobs.clear();
            return ok;
        };

        while (c.rx_bytes.size() - offset >= 8) {
            const uint8_t* p = c.rx_bytes.data() + offset;
            uint32_t obj_id = read_u32(p);
            uint32_t size_op = read_u32(p + 4);
            uint16_t opcode = static_cast<uint16_t>(size_op & 0xFFFFu);
            uint16_t msg_size = static_cast<uint16_t>(size_op >> 16);

            if (msg_size < 8 || (msg_size & 3u) != 0) {
                std::cerr << "[proxy] client #" << c.id
                          << " invalid Wayland msg_size=" << msg_size << "\n";
                return false;
            }
            if (c.rx_bytes.size() - offset < msg_size) {
                break; // wait for more bytes
            }

            const uint8_t* args = p + 8;
            size_t args_len = msg_size - 8;
            ObjType otype = ObjType::Unknown;
            if (auto it = c.obj_types.find(obj_id); it != c.obj_types.end()) {
                otype = it->second;
            }

            bool flush_after = false;

            if (otype == ObjType::Display) {
                if (opcode == 1 && args_len >= 4) { // get_registry(new_id)
                    uint32_t reg_id = read_u32(args);
                    c.obj_types[reg_id] = ObjType::Registry;
                }
            } else if (otype == ObjType::Registry) {
                if (opcode == 0 && args_len >= 12) { // bind(name, iface_str, ver, new_id)
                    uint32_t str_len = read_u32(args + 4);
                    size_t str_padded = align4(str_len);
                    if (8 + str_padded + 8 <= args_len) {
                        std::string iface;
                        if (str_len > 1) {
                            iface.assign(reinterpret_cast<const char*>(args + 8), str_len - 1);
                        }
                        uint32_t new_id = read_u32(args + 8 + str_padded + 4);
                        if (iface == "wl_compositor") {
                            c.obj_types[new_id] = ObjType::Compositor;
                        } else if (iface == "wl_shm") {
                            c.obj_types[new_id] = ObjType::Shm;
                        } else if (iface == "zwp_linux_dmabuf_v1") {
                            c.obj_types[new_id] = ObjType::LinuxDmabuf;
                        } else if (iface == "wl_seat") {
                            c.obj_types[new_id] = ObjType::Seat;
                        }
                        if (g_verbose) {
                            std::cerr << "[proxy] client #" << c.id << " bind "
                                      << iface << " -> id=" << new_id << "\n";
                        }
                    }
                }
            } else if (otype == ObjType::Compositor) {
                if (opcode == 0 && args_len >= 4) { // create_surface(new_id)
                    uint32_t sid = read_u32(args);
                    c.obj_types[sid] = ObjType::Surface;
                    c.surfaces[sid] = SurfaceState{};
                }
            } else if (otype == ObjType::Seat) {
                if (opcode == 1 && args_len >= 4) { // get_keyboard(new_id)
                    uint32_t kid = read_u32(args);
                    c.obj_types[kid] = ObjType::Keyboard;
                }
            } else if (otype == ObjType::Shm) {
                if (opcode == 0 && args_len >= 8) { // create_pool(new_id, fd, int32 size)
                    if (!flush_batch()) return false;
                    uint32_t pool_id = read_u32(args);
                    int32_t pool_size = read_i32(args + 4);
                    if (c.rx_fds.empty() || pool_size <= 0) {
                        std::cerr << "[proxy] wl_shm.create_pool missing fd or bad size\n";
                        return false;
                    }
                    int client_fd = c.rx_fds.front();
                    c.rx_fds.pop_front();

                    auto pool = std::make_shared<ShmPool>();
                    pool->drm = &drm_;
                    pool->client_fd = client_fd;
                    pool->client_size = static_cast<size_t>(pool_size);

                    void* mapped = ::mmap(nullptr, pool->client_size, PROT_READ,
                                          MAP_SHARED, client_fd, 0);
                    if (mapped == MAP_FAILED) {
                        std::cerr << "[proxy] mmap(client shm fd) failed: "
                                  << std::strerror(errno) << "\n";
                        return false;
                    }
                    pool->client_map = static_cast<uint8_t*>(mapped);

                    auto slot = drm_.alloc_direct_shm(pool->client_size);
                    if (!slot.has_value()) {
                        std::cerr << "[proxy] failed to allocate ivshmem direct slot ("
                                  << pool_size << " bytes)\n";
                        return false;
                    }
                    pool->slot = *slot;
                    std::memcpy(pool->slot.mapped, pool->client_map, pool->client_size);
                    std::atomic_thread_fence(std::memory_order_release);

                    c.shm_pools[pool_id] = pool;
                    c.obj_types[pool_id] = ObjType::ShmPool;

                    vgpu_oob_shm_direct_ref ref{};
                    ref.shm_offset = pool->slot.shm_offset;
                    ref.size = static_cast<uint32_t>(pool_size);
                    ref.flags = 0;

                    OobEntry oob{};
                    oob.type = VGPU_OOB_SHM_DIRECT_REF;
                    oob.payload.resize(sizeof(ref));
                    std::memcpy(oob.payload.data(), &ref, sizeof(ref));
                    batch_oobs.push_back(std::move(oob));
                    flush_after = true;

                    if (g_verbose) {
                        std::cerr << "[proxy] client #" << c.id << " wl_shm.create_pool id="
                                  << pool_id << " size=" << pool_size
                                  << " ivshmem_off=0x" << std::hex << ref.shm_offset
                                  << std::dec << "\n";
                    }
                }
            } else if (otype == ObjType::ShmPool) {
                if (opcode == 0 && args_len >= 24) {
                    // create_buffer(new_id, offset, width, height, stride, format)
                    uint32_t buf_id = read_u32(args);
                    ShmBuffer sb{};
                    if (auto it = c.shm_pools.find(obj_id); it != c.shm_pools.end()) {
                        sb.pool = it->second;
                    }
                    sb.offset = read_i32(args + 4);
                    sb.width = read_i32(args + 8);
                    sb.height = read_i32(args + 12);
                    sb.stride = read_i32(args + 16);
                    sb.format = read_u32(args + 20);
                    c.shm_buffers[buf_id] = std::move(sb);
                    c.obj_types[buf_id] = ObjType::ShmBuffer;
                } else if (opcode == 1) { // destroy
                    c.shm_pools.erase(obj_id);
                } else if (opcode == 2 && args_len >= 4) { // resize(int32 new_size)
                    int32_t new_size = read_i32(args);
                    auto it = c.shm_pools.find(obj_id);
                    if (it != c.shm_pools.end() && new_size > 0) {
                        auto& pool = it->second;
                        if (pool->client_map && pool->client_map != MAP_FAILED) {
                            ::munmap(pool->client_map, pool->client_size);
                            pool->client_map = nullptr;
                        }
                        void* mapped = ::mmap(nullptr, static_cast<size_t>(new_size),
                                              PROT_READ, MAP_SHARED, pool->client_fd, 0);
                        if (mapped != MAP_FAILED) {
                            pool->client_map = static_cast<uint8_t*>(mapped);
                            pool->client_size = static_cast<size_t>(new_size);
                            if (static_cast<uint64_t>(new_size) > pool->slot.size) {
                                if (!flush_batch()) return false;
                                auto new_slot = drm_.alloc_direct_shm(static_cast<uint64_t>(new_size));
                                if (new_slot.has_value()) {
                                    std::memcpy(new_slot->mapped, pool->client_map,
                                                pool->client_size);
                                    std::atomic_thread_fence(std::memory_order_release);
                                    drm_.free_direct_shm(pool->slot);
                                    pool->slot = *new_slot;

                                    vgpu_oob_shm_direct_ref ref{};
                                    ref.shm_offset = pool->slot.shm_offset;
                                    ref.size = static_cast<uint32_t>(new_size);
                                    OobEntry oob{};
                                    oob.type = VGPU_OOB_SHM_DIRECT_REF;
                                    oob.payload.resize(sizeof(ref));
                                    std::memcpy(oob.payload.data(), &ref, sizeof(ref));
                                    batch_oobs.push_back(std::move(oob));
                                    flush_after = true;
                                }
                            } else {
                                std::memcpy(pool->slot.mapped, pool->client_map,
                                            pool->client_size);
                                std::atomic_thread_fence(std::memory_order_release);
                            }
                        }
                    }
                }
            } else if (otype == ObjType::ShmBuffer) {
                if (opcode == 0) { // destroy
                    c.shm_buffers.erase(obj_id);
                }
            } else if (otype == ObjType::DmabufBuffer) {
                if (opcode == 0) { // destroy
                    c.dmabuf_buffers.erase(obj_id);
                    c.virgl_buffers.erase(obj_id);
                }
            } else if (otype == ObjType::LinuxDmabuf) {
                if (opcode == 1 && args_len >= 4) { // create_params(new_id)
                    uint32_t pid = read_u32(args);
                    c.obj_types[pid] = ObjType::DmabufParams;
                } else if ((opcode == 2 || opcode == 3) && args_len >= 4) {
                    // get_default_feedback(new_id) / get_surface_feedback(new_id, surface)
                    c.obj_types[read_u32(args)] = ObjType::DmabufFeedback;
                }
            } else if (otype == ObjType::DmabufParams) {
                if (opcode == 0) { // destroy
                    c.virgl_params.erase(obj_id);
                } else if (opcode == 1 && args_len >= 20) {
                    // add(fd, plane_idx, offset, stride, modifier_hi, modifier_lo)
                    if (!flush_batch()) return false;
                    uint32_t plane_idx = read_u32(args);
                    uint32_t dmabuf_offset = read_u32(args + 4);
                    uint32_t dmabuf_stride = read_u32(args + 8);
                    (void)plane_idx;

                    if (c.rx_fds.empty()) {
                        std::cerr << "[proxy] dmabuf_params.add missing fd\n";
                        return false;
                    }
                    int dmabuf_fd = c.rx_fds.front();
                    c.rx_fds.pop_front();

                    // vgpu_drm first: it refuses foreign dma-bufs, whereas
                    // virtio-gpu may wrap one in a new resource.
                    auto resolved = drm_.resolve_dmabuf(dmabuf_fd, virgl_.is_open());
                    std::optional<VirglBo> vbo;
                    if (!resolved.has_value()) {
                        vbo = virgl_.import(dmabuf_fd);
                    }
                    ::close(dmabuf_fd);

                    vgpu_oob_dmabuf_host_ref ref{};
                    if (vbo.has_value()) {
                        auto vb = std::make_shared<VirglBuffer>();
                        vb->virgl = &virgl_;
                        vb->bo = *vbo;
                        c.virgl_params[obj_id] = vb;
                        ref.host_resource_id = vbo->res_id;
                        ref.stride = dmabuf_stride;
                        ref.offset = dmabuf_offset;
                        ref.flags = VGPU_DMABUF_REF_VIRGL;
                    } else if (resolved.has_value()) {
                        ref.host_resource_id = resolved->host_resource_id;
                        ref.width = resolved->width;
                        ref.height = resolved->height;
                        ref.format = resolved->format;
                        ref.stride = dmabuf_stride ? dmabuf_stride : resolved->stride;
                        ref.offset = dmabuf_offset;
                        ref.flags = resolved->flags;
                    } else {
                        std::cerr << "[proxy] foreign/unresolvable dma-buf fd; passing host_res_id=0\n";
                    }

                    OobEntry oob{};
                    oob.type = VGPU_OOB_DMABUF_HOST_REF;
                    oob.payload.resize(sizeof(ref));
                    std::memcpy(oob.payload.data(), &ref, sizeof(ref));
                    batch_oobs.push_back(std::move(oob));
                    flush_after = true;

                    if (g_verbose) {
                        std::cerr << "[proxy] client #" << c.id
                                  << " dmabuf_params.add -> host_res_id="
                                  << ref.host_resource_id << " " << ref.width << "x"
                                  << ref.height << " stride=" << ref.stride << "\n";
                    }
                } else if (opcode == 2) { // create(w, h, format, flags)
                    if (auto it = c.virgl_params.find(obj_id); it != c.virgl_params.end()) {
                        c.virgl_creating[obj_id] = it->second;
                    }
                    if (!flush_batch()) return false;
                    flush_gpu_doorbell_if_needed();
                    flush_after = true;
                } else if (opcode == 3 && args_len >= 16) {
                    // create_immed(new_id, w, h, format, flags)
                    if (!flush_batch()) return false;
                    flush_gpu_doorbell_if_needed();
                    uint32_t buf_id = read_u32(args);
                    c.obj_types[buf_id] = ObjType::DmabufBuffer;
                    c.dmabuf_buffers.insert(buf_id);
                    if (auto it = c.virgl_params.find(obj_id); it != c.virgl_params.end()) {
                        c.virgl_buffers[buf_id] = it->second;
                    }
                    flush_after = true;
                }
            } else if (otype == ObjType::Surface) {
                auto& surf = c.surfaces[obj_id];
                if (opcode == 0) { // destroy
                    c.surfaces.erase(obj_id);
                } else if (opcode == 1 && args_len >= 12) { // attach(buffer_id, x, y)
                    surf.pending_buffer_id = read_u32(args);
                    surf.has_pending_attach = true;
                } else if ((opcode == 2 || opcode == 9) && args_len >= 16) {
                    // damage (logical) / damage_buffer (buffer px)
                    DamageRect r{
                        read_i32(args),
                        read_i32(args + 4),
                        read_i32(args + 8),
                        read_i32(args + 12),
                        opcode == 9,
                    };
                    surf.pending_damage.push_back(r);
                } else if (opcode == 8 && args_len >= 4) { // set_buffer_scale
                    int32_t sc = read_i32(args);
                    if (sc > 0) surf.buffer_scale = sc;
                } else if (opcode == 6) { // commit()
                    bool did_attach = surf.has_pending_attach;
                    if (surf.has_pending_attach) {
                        surf.current_buffer_id = surf.pending_buffer_id;
                        surf.has_pending_attach = false;
                    }
                    if (did_attach || !surf.pending_damage.empty()) {
                        if (auto bit = c.shm_buffers.find(surf.current_buffer_id);
                            bit != c.shm_buffers.end()) {
                            sync_shm_buffer(obj_id, surf, bit->second);
                        } else if (auto vit = c.virgl_buffers.find(surf.current_buffer_id);
                                   vit != c.virgl_buffers.end()) {
                            // The host copies the resource as soon as it sees
                            // the commit: let virgl finish rendering it first.
                            if (!virgl_.wait(vit->second->bo)) {
                                std::cerr << "[proxy] virgl wait failed on res "
                                          << vit->second->bo.res_id << "\n";
                            }
                        } else if (c.dmabuf_buffers.count(surf.current_buffer_id) > 0) {
                            if (!flush_batch()) return false;
                            flush_gpu_doorbell_if_needed();
                        }
                    }
                    surf.pending_damage.clear();
                    flush_after = true;
                }
            }

            batch_wire.insert(batch_wire.end(), p, p + msg_size);
            offset += msg_size;

            if (flush_after) {
                if (!flush_batch()) return false;
            }
        }

        if (!flush_batch()) return false;

        if (offset > 0) {
            c.rx_bytes.erase(c.rx_bytes.begin(),
                             c.rx_bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        }
        return true;
    }

    // Also patches events in place: dma-buf feedback device ids name the host's
    // placeholder, which is rewritten to the guest's virtio-gpu node.
    void inspect_host_events(ClientState& c, uint8_t* wire, size_t len) {
        std::lock_guard<std::mutex> state_lk(c.state_mu);
        size_t off = 0;
        while (len - off >= 8) {
            uint32_t obj_id = read_u32(wire + off);
            uint32_t size_op = read_u32(wire + off + 4);
            uint16_t opcode = static_cast<uint16_t>(size_op & 0xFFFFu);
            uint16_t msg_size = static_cast<uint16_t>(size_op >> 16);
            if (msg_size < 8 || off + msg_size > len) break;

            uint8_t* args = wire + off + 8;
            size_t args_len = msg_size - 8;

            if (obj_id == 1 && opcode == 1 && args_len >= 4) {
                // wl_display.delete_id(uint32 id)
                uint32_t dead_id = read_u32(args);
                c.obj_types.erase(dead_id);
                c.shm_pools.erase(dead_id);
                c.shm_buffers.erase(dead_id);
                c.dmabuf_buffers.erase(dead_id);
                c.virgl_buffers.erase(dead_id);
                c.virgl_params.erase(dead_id);
                c.surfaces.erase(dead_id);
            } else {
                auto it = c.obj_types.find(obj_id);
                ObjType t = it != c.obj_types.end() ? it->second : ObjType::Unknown;
                if (t == ObjType::DmabufParams && opcode == 0 && args_len >= 4) {
                    // zwp_linux_buffer_params_v1.created(new_id buffer)
                    uint32_t buf_id = read_u32(args);
                    c.obj_types[buf_id] = ObjType::DmabufBuffer;
                    c.dmabuf_buffers.insert(buf_id);
                    if (auto vit = c.virgl_creating.find(obj_id); vit != c.virgl_creating.end()) {
                        c.virgl_buffers[buf_id] = vit->second;
                        c.virgl_creating.erase(vit);
                    }
                } else if (t == ObjType::DmabufParams && opcode == 1) {
                    // zwp_linux_buffer_params_v1.failed
                    c.virgl_creating.erase(obj_id);
                } else if (t == ObjType::DmabufFeedback && (opcode == 2 || opcode == 4) &&
                           args_len >= 4 + sizeof(dev_t) && read_u32(args) == sizeof(dev_t) &&
                           virgl_.is_open()) {
                    // zwp_linux_dmabuf_feedback_v1.main_device / tranche_target_device
                    dev_t dev = virgl_.device_id();
                    std::memcpy(args + 4, &dev, sizeof(dev));
                }
            }

            off += msg_size;
        }
    }

    void handle_host_wayland_wire(uint32_t client_id, const std::vector<uint8_t>& payload) {
        if (payload.size() < sizeof(vgpu_wl_wire_header)) return;

        std::shared_ptr<ClientState> client;
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            auto it = clients_.find(client_id);
            if (it == clients_.end()) return;
            client = it->second;
        }

        vgpu_wl_wire_header wh{};
        std::memcpy(&wh, payload.data(), sizeof(wh));
        size_t pos = sizeof(wh);
        if (pos + wh.wire_len > payload.size()) return;

        std::vector<uint8_t> wire_copy(payload.data() + pos, payload.data() + pos + wh.wire_len);
        const uint8_t* wire_data = wire_copy.data();
        pos += wh.wire_len;

        inspect_host_events(*client, wire_copy.data(), wh.wire_len);

        // Convert any VGPU_OOB_INLINE_BLOB descriptors into local memfds for SCM_RIGHTS
        std::vector<int> out_fds;
        for (uint32_t i = 0; i < wh.oob_count; ++i) {
            if (pos + sizeof(vgpu_oob_header) > payload.size()) break;
            vgpu_oob_header oh{};
            std::memcpy(&oh, payload.data() + pos, sizeof(oh));
            pos += sizeof(oh);
            if (pos + oh.length > payload.size()) break;

            if (oh.type == VGPU_OOB_INLINE_BLOB && oh.length >= sizeof(vgpu_oob_inline_blob)) {
                vgpu_oob_inline_blob blob{};
                std::memcpy(&blob, payload.data() + pos, sizeof(blob));
                if (sizeof(blob) + blob.size <= oh.length) {
                    int mfd = ::memfd_create("vgpu-inline-blob", MFD_CLOEXEC);
                    if (mfd >= 0) {
                        const uint8_t* data = payload.data() + pos + sizeof(blob);
                        size_t written = 0;
                        while (written < blob.size) {
                            ssize_t w = ::write(mfd, data + written, blob.size - written);
                            if (w <= 0) break;
                            written += static_cast<size_t>(w);
                        }
                        ::lseek(mfd, 0, SEEK_SET);
                        out_fds.push_back(mfd);
                    }
                }
            }
            pos += oh.length;
        }

        std::lock_guard<std::mutex> slk(client->send_mu);
        size_t sent = 0;
        bool fds_sent = out_fds.empty();
        while (sent < wh.wire_len) {
            iovec iov{};
            iov.iov_base = const_cast<uint8_t*>(wire_data + sent);
            iov.iov_len = wh.wire_len - sent;

            msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;

            std::vector<char> cmsg_buf;
            if (!fds_sent) {
                size_t fds_bytes = out_fds.size() * sizeof(int);
                cmsg_buf.resize(CMSG_SPACE(fds_bytes), 0);
                msg.msg_control = cmsg_buf.data();
                msg.msg_controllen = cmsg_buf.size();
                cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
                cmsg->cmsg_level = SOL_SOCKET;
                cmsg->cmsg_type = SCM_RIGHTS;
                cmsg->cmsg_len = CMSG_LEN(fds_bytes);
                std::memcpy(CMSG_DATA(cmsg), out_fds.data(), fds_bytes);
            }

            ssize_t n = ::sendmsg(client->fd, &msg, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            sent += static_cast<size_t>(n);
            fds_sent = true;
        }

        for (int mfd : out_fds) {
            ::close(mfd);
        }
    }

    DrmClient& drm_;
    VirglClient& virgl_;
    ControlTransport& transport_;

    std::mutex doorbell_mu_;
    uint64_t last_notified_head_ = 0;

    std::atomic<uint32_t> next_client_id_{1};
    std::mutex clients_mu_;
    std::unordered_map<uint32_t, std::shared_ptr<ClientState>> clients_;

    std::atomic<uint32_t> next_vk_client_id_{1};
    std::mutex vk_clients_mu_;
    std::unordered_map<uint32_t, std::shared_ptr<VkClientState>> vk_clients_;
};

int create_wayland_listener(const std::string& socket_name, std::string& out_path) {
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || runtime_dir[0] == '\0') {
        runtime_dir = "/tmp";
    }
    out_path = std::string(runtime_dir) + "/" + socket_name;
    ::unlink(out_path.c_str());

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::cerr << "[proxy] socket() failed: " << std::strerror(errno) << "\n";
        return -1;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (out_path.size() >= sizeof(addr.sun_path)) {
        std::cerr << "[proxy] socket path too long: " << out_path << "\n";
        ::close(fd);
        return -1;
    }
    std::strncpy(addr.sun_path, out_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[proxy] bind(" << out_path << ") failed: "
                  << std::strerror(errno) << "\n";
        ::close(fd);
        return -1;
    }
    ::chmod(out_path.c_str(), 0770);

    if (::listen(fd, 16) < 0) {
        std::cerr << "[proxy] listen() failed: " << std::strerror(errno) << "\n";
        ::close(fd);
        return -1;
    }

    return fd;
}

void print_usage(const char* argv0) {
    std::cerr
        << "Usage: " << argv0 << " [options]\n"
        << "Options:\n"
        << "  --virtio <path>      Virtio-serial device (default: " << VGPU_VIRTIO_DEV_PATH << ")\n"
        << "  --tcp <host:port>    Connect via TCP instead of virtio-serial\n"
        << "  --unix <path>        Connect via Unix domain socket\n"
        << "  --socket <name>      Wayland socket name under $XDG_RUNTIME_DIR (default: wayland-vgpu)\n"
        << "  --drm-device <path>  Override vgpu_drm render node (default: auto-discover)\n"
        << "  -v, --verbose        Verbose logging\n";
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    TransportConfig tcfg{};
    std::string socket_name = "wayland-vgpu";
    std::string drm_path;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--virtio" && i + 1 < argc) {
            tcfg.kind = TransportKind::VirtioSerial;
            tcfg.path = argv[++i];
        } else if (arg == "--unix" && i + 1 < argc) {
            tcfg.kind = TransportKind::UnixSocket;
            tcfg.path = argv[++i];
        } else if (arg == "--tcp" && i + 1 < argc) {
            tcfg.kind = TransportKind::Tcp;
            std::string hp = argv[++i];
            auto colon = hp.rfind(':');
            if (colon == std::string::npos) {
                std::cerr << "Invalid --tcp format, expected host:port\n";
                return 1;
            }
            tcfg.tcp_host = hp.substr(0, colon);
            tcfg.tcp_port = static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)));
        } else if (arg == "--socket" && i + 1 < argc) {
            socket_name = argv[++i];
        } else if (arg == "--drm-device" && i + 1 < argc) {
            drm_path = argv[++i];
        } else if (arg == "-v" || arg == "--verbose") {
            g_verbose = true;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    DrmClient drm;
    if (!drm.open_device(drm_path)) {
        std::cerr << "[proxy] ERROR: vgpu_drm.ko must be loaded first.\n";
        return 1;
    }

    ControlTransport transport;
    if (!transport.connect_to_host(tcfg)) {
        return 1;
    }

    vgpu_msg_hello hello{};
    hello.protocol_version = VGPU_SHM_VERSION;
    hello.flags = 0;
    if (auto info = drm.get_shm_info()) {
        hello.shm_size = info->total_size;
    }
    if (!transport.send_frame(VGPU_MSG_HELLO, 0, &hello, sizeof(hello))) {
        std::cerr << "[proxy] failed to send HELLO\n";
        return 1;
    }

    std::string listen_path;
    int listen_fd = create_wayland_listener(socket_name, listen_path);
    if (listen_fd < 0) {
        return 1;
    }

    std::string vk_listen_path;
    int vk_listen_fd = create_wayland_listener(VGPU_VK_SOCK_NAME, vk_listen_path);
    if (vk_listen_fd >= 0) {
        ::chmod(vk_listen_path.c_str(), 0666);
    }

    std::cerr << "[proxy] listening on " << listen_path
              << " (use WAYLAND_DISPLAY=" << socket_name << ")\n";
    if (vk_listen_fd >= 0) {
        std::cerr << "[proxy] Vulkan RPC socket listening on " << vk_listen_path << "\n";
    }

    VirglClient virgl;
    if (!virgl.open_device()) {
        std::cerr << "[proxy] no virtio-gpu render node: GL clients cannot use virgl buffers\n";
    }

    WaylandProxy proxy(drm, virgl, transport);

    std::thread reader_thread([&]() { proxy.host_reader_main(); });
    std::thread doorbell_thread([&]() { proxy.doorbell_thread_main(); });

    while (g_running.load()) {
        auto clients = proxy.snapshot_clients();
        auto vk_clients = proxy.snapshot_vk_clients();
        std::vector<pollfd> pfds;
        pfds.reserve(2 + clients.size() + vk_clients.size());
        pfds.push_back(pollfd{listen_fd, POLLIN, 0});
        pfds.push_back(pollfd{vk_listen_fd, POLLIN, 0});
        for (const auto& c : clients) {
            pfds.push_back(pollfd{c->fd, POLLIN, 0});
        }
        for (const auto& vc : vk_clients) {
            pfds.push_back(pollfd{vc->fd, POLLIN, 0});
        }

        int ret = ::poll(pfds.data(), pfds.size(), 100);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue;

        if (pfds[0].revents & POLLIN) {
            int cfd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd >= 0) {
                proxy.add_client(cfd);
            }
        }
        if (vk_listen_fd >= 0 && (pfds[1].revents & POLLIN)) {
            int vfd = ::accept4(vk_listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (vfd >= 0) {
                proxy.add_vk_client(vfd);
            }
        }

        size_t base = 2;
        for (size_t i = 0; i < clients.size(); ++i) {
            short ev = pfds[base + i].revents;
            if (ev & (POLLIN | POLLHUP | POLLERR)) {
                if (!proxy.handle_client_readable(clients[i])) {
                    proxy.disconnect_client(clients[i]->id, true);
                }
            }
        }
        size_t vk_base = base + clients.size();
        for (size_t i = 0; i < vk_clients.size(); ++i) {
            short ev = pfds[vk_base + i].revents;
            if (ev & (POLLIN | POLLHUP | POLLERR)) {
                if (!proxy.handle_vk_client_readable(vk_clients[i])) {
                    proxy.disconnect_vk_client(vk_clients[i]->id);
                }
            }
        }
    }

    g_running.store(false);
    transport.close_transport();
    ::close(listen_fd);
    ::unlink(listen_path.c_str());
    if (vk_listen_fd >= 0) {
        ::close(vk_listen_fd);
        ::unlink(vk_listen_path.c_str());
    }

    if (reader_thread.joinable()) reader_thread.join();
    if (doorbell_thread.joinable()) doorbell_thread.join();

    return 0;
}
