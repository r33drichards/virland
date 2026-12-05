import Foundation
import Darwin
import CVgpuProtocol

enum ControlEndpoint {
    /// Connects to QEMU's `-chardev socket,path=...,server=on,wait=off` Unix socket.
    case connectUnix(String)
    /// Listens on a Unix domain socket path.
    case listenUnix(String)
    /// Listens on a TCP port (0.0.0.0:port).
    case listenTcp(UInt16)
}

final class ControlServer {
    let endpoint: ControlEndpoint
    var onMessage: ((vgpu_ctrl_header, Data) -> Void)?
    var onDisconnect: (() -> Void)?

    private let ioQueue = DispatchQueue(label: "org.vgpu.control-io")
    private let writeLock = NSLock()
    private var activeFd: Int32 = -1
    private var listenFd: Int32 = -1
    private var running = false

    init(endpoint: ControlEndpoint) {
        self.endpoint = endpoint
    }

    func start() {
        running = true
        ioQueue.async { [weak self] in
            self?.runLoop()
        }
    }

    func stop() {
        running = false
        writeLock.lock()
        if activeFd >= 0 {
            Darwin.shutdown(activeFd, SHUT_RDWR)
            Darwin.close(activeFd)
            activeFd = -1
        }
        writeLock.unlock()
        if listenFd >= 0 {
            Darwin.close(listenFd)
            listenFd = -1
        }
    }

    @discardableResult
    func sendFrame(type: vgpu_msg_type, clientId: UInt32, payload: Data = Data()) -> Bool {
        writeLock.lock()
        defer { writeLock.unlock() }
        guard activeFd >= 0 else { return false }

        var hdr = vgpu_ctrl_header(
            magic: VGPU_CTRL_MAGIC,
            type: type.rawValue,
            client_id: clientId,
            length: UInt32(payload.count)
        )

        let okHdr = withUnsafeBytes(of: &hdr) { raw -> Bool in
            writeAll(fd: activeFd, ptr: raw.baseAddress!, count: raw.count)
        }
        if !okHdr { return false }

        if !payload.isEmpty {
            let okBody = payload.withUnsafeBytes { raw -> Bool in
                writeAll(fd: activeFd, ptr: raw.baseAddress!, count: raw.count)
            }
            if !okBody { return false }
        }
        return true
    }

    private func runLoop() {
        switch endpoint {
        case .connectUnix(let path):
            runConnectUnixLoop(path: path)
        case .listenUnix(let path):
            runListenUnixLoop(path: path)
        case .listenTcp(let port):
            runListenTcpLoop(port: port)
        }
    }

    private func runConnectUnixLoop(path: String) {
        fputs("[ctrl] connecting to QEMU chardev unix socket \(path)...\n", stderr)
        while running {
            let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
            guard fd >= 0 else {
                usleep(500_000)
                continue
            }
            var addr = sockaddr_un()
            addr.sun_family = sa_family_t(AF_UNIX)
            let pathBytes = Array(path.utf8)
            if pathBytes.count >= MemoryLayout.size(ofValue: addr.sun_path) {
                fputs("[ctrl] unix socket path too long: \(path)\n", stderr)
                Darwin.close(fd)
                return
            }
            withUnsafeMutablePointer(to: &addr.sun_path) { sunPathPtr in
                sunPathPtr.withMemoryRebound(to: UInt8.self, capacity: pathBytes.count + 1) { dst in
                    for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
                    dst[pathBytes.count] = 0
                }
            }
            let rc = withUnsafePointer(to: &addr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
                }
            }
            if rc == 0 {
                fputs("[ctrl] connected to \(path)\n", stderr)
                serveClient(fd: fd)
                fputs("[ctrl] disconnected from \(path), retrying...\n", stderr)
            } else {
                Darwin.close(fd)
            }
            usleep(500_000)
        }
    }

    private func runListenUnixLoop(path: String) {
        Darwin.unlink(path)
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else {
            fputs("[ctrl] socket(AF_UNIX) failed\n", stderr)
            return
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(path.utf8)
        withUnsafeMutablePointer(to: &addr.sun_path) { sunPathPtr in
            sunPathPtr.withMemoryRebound(to: UInt8.self, capacity: pathBytes.count + 1) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
                dst[pathBytes.count] = 0
            }
        }
        let brc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard brc == 0, Darwin.listen(fd, 4) == 0 else {
            fputs("[ctrl] failed to bind/listen unix \(path): errno=\(errno)\n", stderr)
            Darwin.close(fd)
            return
        }
        chmod(path, 0o666)
        self.listenFd = fd
        fputs("[ctrl] listening on unix socket \(path)\n", stderr)
        while running {
            let cfd = Darwin.accept(fd, nil, nil)
            if cfd >= 0 {
                fputs("[ctrl] guest proxy connected via unix socket\n", stderr)
                serveClient(fd: cfd)
                fputs("[ctrl] guest proxy disconnected\n", stderr)
            }
        }
    }

    private func runListenTcpLoop(port: UInt16) {
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else {
            fputs("[ctrl] socket(AF_INET) failed\n", stderr)
            return
        }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        addr.sin_addr = in_addr(s_addr: INADDR_ANY)

        let brc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(fd, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard brc == 0, Darwin.listen(fd, 4) == 0 else {
            fputs("[ctrl] failed to bind/listen TCP :\(port): errno=\(errno)\n", stderr)
            Darwin.close(fd)
            return
        }
        self.listenFd = fd
        fputs("[ctrl] listening on TCP 0.0.0.0:\(port)\n", stderr)
        while running {
            let cfd = Darwin.accept(fd, nil, nil)
            if cfd >= 0 {
                var nodelay: Int32 = 1
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, socklen_t(MemoryLayout<Int32>.size))
                fputs("[ctrl] guest proxy connected via TCP\n", stderr)
                serveClient(fd: cfd)
                fputs("[ctrl] guest proxy disconnected\n", stderr)
            }
        }
    }

    private func serveClient(fd: Int32) {
        var nosig: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, socklen_t(MemoryLayout<Int32>.size))

        writeLock.lock()
        activeFd = fd
        writeLock.unlock()

        var hdr = vgpu_ctrl_header()
        let hdrSize = MemoryLayout<vgpu_ctrl_header>.size

        while running {
            let okHdr = withUnsafeMutableBytes(of: &hdr) { raw -> Bool in
                readAll(fd: fd, ptr: raw.baseAddress!, count: hdrSize)
            }
            if !okHdr { break }

            if hdr.magic != VGPU_CTRL_MAGIC {
                fputs("[ctrl] bad magic 0x\(String(hdr.magic, radix: 16)), closing stream\n", stderr)
                break
            }
            if hdr.length > VGPU_CTRL_MAX_PAYLOAD {
                fputs("[ctrl] payload too large (\(hdr.length)), closing stream\n", stderr)
                break
            }

            var payload = Data(count: Int(hdr.length))
            if hdr.length > 0 {
                let okBody = payload.withUnsafeMutableBytes { raw -> Bool in
                    readAll(fd: fd, ptr: raw.baseAddress!, count: Int(hdr.length))
                }
                if !okBody { break }
            }

            onMessage?(hdr, payload)
        }

        writeLock.lock()
        if activeFd == fd {
            activeFd = -1
        }
        writeLock.unlock()
        Darwin.close(fd)
        onDisconnect?()
    }

    private func readAll(fd: Int32, ptr: UnsafeMutableRawPointer, count: Int) -> Bool {
        var got = 0
        while got < count {
            let n = Darwin.read(fd, ptr.advanced(by: got), count - got)
            if n < 0 {
                if errno == EINTR { continue }
                return false
            }
            if n == 0 { return false }
            got += n
        }
        return true
    }

    private func writeAll(fd: Int32, ptr: UnsafeRawPointer, count: Int) -> Bool {
        var sent = 0
        while sent < count {
            let n = Darwin.write(fd, ptr.advanced(by: sent), count - sent)
            if n < 0 {
                if errno == EINTR { continue }
                return false
            }
            if n == 0 { return false }
            sent += n
        }
        return true
    }
}
