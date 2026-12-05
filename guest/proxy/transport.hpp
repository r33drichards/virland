#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "protocol.h"

enum class TransportKind {
    VirtioSerial,
    UnixSocket,
    Tcp,
};

struct TransportConfig {
    TransportKind kind = TransportKind::VirtioSerial;
    std::string path = VGPU_VIRTIO_DEV_PATH;
    std::string tcp_host = "192.168.64.1";
    uint16_t tcp_port = 5900;
};

class ControlTransport {
public:
    ControlTransport() = default;
    ~ControlTransport();

    ControlTransport(const ControlTransport&) = delete;
    ControlTransport& operator=(const ControlTransport&) = delete;

    bool connect_to_host(const TransportConfig& cfg);
    void close_transport();
    bool is_open() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    bool send_frame(uint32_t type, uint32_t client_id,
                    const void* payload, uint32_t length);

    bool recv_frame(vgpu_ctrl_header& hdr, std::vector<uint8_t>& payload);

private:
    bool write_all(const uint8_t* data, size_t len);
    bool read_all(uint8_t* data, size_t len);

    int fd_ = -1;
    std::mutex write_mu_;
};
