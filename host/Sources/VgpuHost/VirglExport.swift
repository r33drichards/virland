import Foundation
import IOSurface
import Metal

/// Client of QEMU's virtio-gpu-gl `iosurface-export` socket (patched QEMU, see
/// utm-qemu/include/hw/display/vgpu-iosurface-export.h).
///
/// Guest GL clients render with Mesa virgl into virtio-gpu resources; the proxy
/// forwards each wl_buffer's resource id. On commit we ask QEMU to copy that
/// resource into an IOSurface it owns (one per resource, reused), then sample
/// the IOSurface as a Metal texture. Requests are synchronous: QEMU replies
/// after the copy has finished on the GPU (~0.6 ms at 1280x800).
final class VirglExport {
    // Wire protocol (all little-endian, native layout).
    private static let magic: UInt32 = 0x5845_4756 // "VGEX"
    private static let opExport: UInt32 = 1
    private static let opRelease: UInt32 = 2

    private struct Request {
        var magic: UInt32
        var op: UInt32
        var resId: UInt32
        var flags: UInt32
    }

    private struct Reply {
        var magic: UInt32 = 0
        var status: UInt32 = 0
        var resId: UInt32 = 0
        var iosurfaceId: UInt32 = 0
        var width: UInt32 = 0
        var height: UInt32 = 0
        var created: UInt32 = 0
        var copyUs: UInt32 = 0
        var seq: UInt64 = 0
    }

    private struct Entry {
        let iosurfaceId: UInt32
        let surface: IOSurfaceRef
        let texture: MTLTexture
    }

    let socketPath: String
    var verbose = false
    private let device: MTLDevice
    private var fd: Int32 = -1
    private var entries: [UInt32: Entry] = [:]
    private var lastConnectAttempt = Date.distantPast
    private var exports: UInt64 = 0
    private var totalRoundTripUs: UInt64 = 0
    private var totalCopyUs: UInt64 = 0

    init(socketPath: String, device: MTLDevice) {
        self.socketPath = socketPath
        self.device = device
    }

    deinit {
        if fd >= 0 { close(fd) }
    }

    /// Copies virgl resource `resId` into its IOSurface and returns a texture
    /// over it (BGRA, top row first). nil if QEMU is unreachable or the
    /// resource is unknown.
    func export(resId: UInt32) -> MTLTexture? {
        let t0 = DispatchTime.now().uptimeNanoseconds
        guard let rep = transact(op: Self.opExport, resId: resId) else { return nil }
        guard rep.status == 0 else {
            fputs("[virgl] export res \(resId) failed: \(String(cString: strerror(Int32(rep.status))))\n", stderr)
            return nil
        }
        let rtUs = (DispatchTime.now().uptimeNanoseconds - t0) / 1000
        exports += 1
        totalRoundTripUs += rtUs
        totalCopyUs += UInt64(rep.copyUs)
        if verbose && (exports <= 3 || exports % 300 == 0) {
            fputs("[virgl] export #\(exports) res \(resId) -> iosurface \(rep.iosurfaceId) \(rep.width)x\(rep.height) " +
                  "copy \(rep.copyUs)us rt \(rtUs)us (avg copy \(totalCopyUs / exports)us, " +
                  "avg rt \(totalRoundTripUs / exports)us)\n", stderr)
        }

        if let e = entries[resId], e.iosurfaceId == rep.iosurfaceId, rep.created == 0,
           e.texture.width == Int(rep.width), e.texture.height == Int(rep.height) {
            return e.texture
        }
        guard let surface = IOSurfaceLookup(rep.iosurfaceId) else {
            fputs("[virgl] IOSurfaceLookup(\(rep.iosurfaceId)) failed\n", stderr)
            entries.removeValue(forKey: resId)
            return nil
        }
        let td = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .bgra8Unorm,
            width: Int(rep.width),
            height: Int(rep.height),
            mipmapped: false
        )
        td.usage = [.shaderRead]
        td.storageMode = .shared
        guard let tex = device.makeTexture(descriptor: td, iosurface: surface, plane: 0) else {
            fputs("[virgl] makeTexture(iosurface:) failed for res \(resId)\n", stderr)
            return nil
        }
        entries[resId] = Entry(iosurfaceId: rep.iosurfaceId, surface: surface, texture: tex)
        return tex
    }

    /// The guest destroyed the wl_buffer: QEMU may drop its IOSurface.
    func release(resId: UInt32) {
        guard entries.removeValue(forKey: resId) != nil else { return }
        _ = transact(op: Self.opRelease, resId: resId)
    }

    // MARK: - Socket

    private func transact(op: UInt32, resId: UInt32) -> Reply? {
        if fd < 0 && !connect() { return nil }
        var req = Request(magic: Self.magic, op: op, resId: resId, flags: 0)
        var rep = Reply()
        let ok = withUnsafeBytes(of: &req) { writeAll($0) } &&
                 withUnsafeMutableBytes(of: &rep) { readAll($0) }
        guard ok, rep.magic == Self.magic, rep.resId == resId else {
            fputs("[virgl] export socket error (\(String(cString: strerror(errno)))); reconnecting later\n", stderr)
            disconnect()
            return nil
        }
        return rep
    }

    private func connect() -> Bool {
        // Don't hammer a QEMU that is not there: retry at most once a second.
        guard Date().timeIntervalSince(lastConnectAttempt) > 1 else { return false }
        lastConnectAttempt = Date()

        let s = socket(AF_UNIX, SOCK_STREAM, 0)
        guard s >= 0 else { return false }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(socketPath.utf8)
        guard pathBytes.count < MemoryLayout.size(ofValue: addr.sun_path) else { close(s); return false }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            raw.copyBytes(from: pathBytes)
        }
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard rc == 0 else {
            fputs("[virgl] connect(\(socketPath)) failed: \(String(cString: strerror(errno)))\n", stderr)
            close(s)
            return false
        }
        // A wedged QEMU must not hang the compositor forever.
        var tv = timeval(tv_sec: 1, tv_usec: 0)
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var one: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        fd = s
        fputs("[virgl] connected to QEMU export socket \(socketPath)\n", stderr)
        return true
    }

    private func disconnect() {
        if fd >= 0 { close(fd) }
        fd = -1
        entries.removeAll() // QEMU releases a client's surfaces when it goes away
    }

    private func writeAll(_ buf: UnsafeRawBufferPointer) -> Bool {
        var off = 0
        while off < buf.count {
            let n = write(fd, buf.baseAddress! + off, buf.count - off)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 { return false }
            off += n
        }
        return true
    }

    private func readAll(_ buf: UnsafeMutableRawBufferPointer) -> Bool {
        var off = 0
        while off < buf.count {
            let n = read(fd, buf.baseAddress! + off, buf.count - off)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 { return false }
            off += n
        }
        return true
    }
}
