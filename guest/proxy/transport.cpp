#include "transport.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

ControlTransport::~ControlTransport() {
    close_transport();
}

void ControlTransport::close_transport() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool ControlTransport::connect_to_host(const TransportConfig& cfg) {
    close_transport();

    if (cfg.kind == TransportKind::VirtioSerial) {
        int fd = ::open(cfg.path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            std::cerr << "[transport] failed to open virtio-serial " << cfg.path
                      << ": " << std::strerror(errno) << "\n";
            return false;
        }
        fd_ = fd;
        std::cerr << "[transport] opened virtio-serial " << cfg.path << "\n";
        return true;
    }

    if (cfg.kind == TransportKind::UnixSocket) {
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            std::cerr << "[transport] socket(AF_UNIX) failed: "
                      << std::strerror(errno) << "\n";
            return false;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (cfg.path.size() >= sizeof(addr.sun_path)) {
            std::cerr << "[transport] unix socket path too long\n";
            ::close(fd);
            return false;
        }
        std::strncpy(addr.sun_path, cfg.path.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            std::cerr << "[transport] connect(" << cfg.path << ") failed: "
                      << std::strerror(errno) << "\n";
            ::close(fd);
            return false;
        }
        fd_ = fd;
        std::cerr << "[transport] connected unix socket " << cfg.path << "\n";
        return true;
    }

    // TCP
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string port_str = std::to_string(cfg.tcp_port);
    int gai = ::getaddrinfo(cfg.tcp_host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0) {
        std::cerr << "[transport] getaddrinfo(" << cfg.tcp_host << ":" << port_str
                  << ") failed: " << gai_strerror(gai) << "\n";
        return false;
    }

    int fd = -1;
    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);

    if (fd < 0) {
        std::cerr << "[transport] failed to connect TCP " << cfg.tcp_host
                  << ":" << cfg.tcp_port << ": " << std::strerror(errno) << "\n";
        return false;
    }

    fd_ = fd;
    std::cerr << "[transport] connected TCP " << cfg.tcp_host
              << ":" << cfg.tcp_port << "\n";
    return true;
}

bool ControlTransport::write_all(const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::write(fd_, data + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(100);
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool ControlTransport::read_all(uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        pollfd pfd{fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) return false;
            return false;
        }
        if (pr == 0) {
            if (fd_ < 0) return false;
            continue;
        }
        ssize_t n = ::read(fd_, data + got, len - got);
        if (n < 0) {
            if (errno == EINTR) return false;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool ControlTransport::send_frame(uint32_t type, uint32_t client_id,
                                  const void* payload, uint32_t length) {
    std::lock_guard<std::mutex> lk(write_mu_);
    if (fd_ < 0) return false;

    vgpu_ctrl_header hdr{};
    hdr.magic = VGPU_CTRL_MAGIC;
    hdr.type = type;
    hdr.client_id = client_id;
    hdr.length = length;

    if (!write_all(reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr))) {
        return false;
    }
    if (length > 0 && payload != nullptr) {
        if (!write_all(reinterpret_cast<const uint8_t*>(payload), length)) {
            return false;
        }
    }
    return true;
}

bool ControlTransport::recv_frame(vgpu_ctrl_header& hdr, std::vector<uint8_t>& payload) {
    if (fd_ < 0) return false;

    if (!read_all(reinterpret_cast<uint8_t*>(&hdr), sizeof(hdr))) {
        return false;
    }
    if (hdr.magic != VGPU_CTRL_MAGIC) {
        std::cerr << "[transport] protocol error: bad magic 0x"
                  << std::hex << hdr.magic << std::dec << "\n";
        return false;
    }
    if (hdr.length > VGPU_CTRL_MAX_PAYLOAD) {
        std::cerr << "[transport] protocol error: payload too large ("
                  << hdr.length << ")\n";
        return false;
    }

    payload.resize(hdr.length);
    if (hdr.length > 0) {
        if (!read_all(payload.data(), hdr.length)) {
            return false;
        }
    }
    return true;
}
