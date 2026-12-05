import Foundation
import IOSurface
import Metal

/// Client of QEMU's virtio-gpu-gl `iosurface-export` socket (patched QEMU, see
/// qemu/README.md; protocol in include/hw/display/vgpu-iosurface-export.h).
///
/// Guest GL clients render with Mesa virgl into virtio-gpu resources; the proxy
/// forwards each wl_buffer's resource id. On commit we ask QEMU to copy that
/// resource into an IOSurface it owns (one per resource, reused) and sample the
/// IOSurface as a Metal texture.
///
/// Nothing here blocks the main thread on QEMU: requests are written and the
/// call returns; QEMU replies, in request order, once its copy has completed on
/// the GPU, and the reply is handled on the main queue.
final class VirglExport {
    // Wire protocol (all little-endian, native layout).
    private static let magic: UInt32 = 0x5845_4756 // "VGEX"
    private static let opExport: UInt32 = 1
    private static let opRelease: UInt32 = 2
    private static let replySize = MemoryLayout<Reply>.size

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

    /// A request waiting for its reply (replies come back in this order).
    private struct Pending {
        let op: UInt32
        let resId: UInt32
        let sentAt: UInt64
        let completion: ((MTLTexture?) -> Void)?
    }

    let socketPath: String
    var verbose = false
    /// VGPU_VIRGL_PROBE=1: log pixel (0,0) of every exported frame (tests).
    /// Read through Metal, like a present: IOSurfaceLock would wait for the
    /// GPU and hide a reply that came before the copy finished.
    private let probe = ProcessInfo.processInfo.environment["VGPU_VIRGL_PROBE"] != nil
    private lazy var probeQueue = device.makeCommandQueue()
    private let device: MTLDevice
    private var fd: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var rxBuffer = [UInt8]()
    private var pending: [Pending] = []
    private var entries: [UInt32: Entry] = [:]
    private var lastConnectAttempt = Date.distantPast
    private var exports: UInt64 = 0
    private var totalRoundTripUs: UInt64 = 0
    private var totalCopyUs: UInt64 = 0
    private var maxInFlight = 0

    init(socketPath: String, device: MTLDevice) {
        self.socketPath = socketPath
        self.device = device
    }

    deinit {
        disconnect()
    }

    /// Asks QEMU to copy virgl resource `resId` into its IOSurface. Calls
    /// `completion` on the main queue with a texture over it (BGRA, top row
    /// first, complete on the GPU), or nil if QEMU is unreachable or the
    /// resource is unknown.
    func export(resId: UInt32, completion: @escaping (MTLTexture?) -> Void) {
        guard send(op: Self.opExport, resId: resId, completion: completion) else {
            completion(nil)
            return
        }
    }

    /// The guest destroyed the wl_buffer: QEMU may drop its IOSurface.
    func release(resId: UInt32) {
        guard entries.removeValue(forKey: resId) != nil else { return }
        _ = send(op: Self.opRelease, resId: resId, completion: nil)
    }

    // MARK: - Replies

    private func handle(_ rep: Reply, for p: Pending) {
        guard p.op == Self.opExport else { return }
        guard rep.status == 0 else {
            fputs("[virgl] export res \(p.resId) failed: \(String(cString: strerror(Int32(rep.status))))\n", stderr)
            p.completion?(nil)
            return
        }
        let rtUs = (DispatchTime.now().uptimeNanoseconds - p.sentAt) / 1000
        exports += 1
        totalRoundTripUs += rtUs
        totalCopyUs += UInt64(rep.copyUs)
        if verbose && (exports <= 3 || exports % 300 == 0) {
            fputs("[virgl] export #\(exports) res \(p.resId) -> iosurface \(rep.iosurfaceId) " +
                  "\(rep.width)x\(rep.height) gpu \(rep.copyUs)us rt \(rtUs)us " +
                  "(avg gpu \(totalCopyUs / exports)us, avg rt \(totalRoundTripUs / exports)us, " +
                  "max in flight \(maxInFlight))\n", stderr)
        }
        let tex = texture(for: rep)
        if probe, let tex = tex {
            logProbe(resId: p.resId, texture: tex)
        }
        p.completion?(tex)
    }

    private func texture(for rep: Reply) -> MTLTexture? {
        let resId = rep.resId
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

    private func logProbe(resId: UInt32, texture: MTLTexture) {
        guard let q = probeQueue, let cb = q.makeCommandBuffer(),
              let buf = device.makeBuffer(length: 256, options: .storageModeShared),
              let blit = cb.makeBlitCommandEncoder() else { return }
        // the test client encodes its frame number in pixel (0,0)
        blit.copy(from: texture, sourceSlice: 0, sourceLevel: 0,
                  sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                  sourceSize: MTLSize(width: 1, height: 1, depth: 1),
                  to: buf, destinationOffset: 0, destinationBytesPerRow: 256,
                  destinationBytesPerImage: 256)
        blit.endEncoding()
        cb.addCompletedHandler { _ in
            let px = buf.contents().assumingMemoryBound(to: UInt8.self) // BGRA
            let line = "[virgl-probe] res \(resId) px \(px[2]) \(px[1]) \(px[0])\n"
            DispatchQueue.main.async { fputs(line, stderr) }
        }
        cb.commit()
    }

    private func onReadable() {
        var buf = [UInt8](repeating: 0, count: 4096)
        let n = buf.withUnsafeMutableBytes { read(fd, $0.baseAddress, $0.count) }
        if n < 0 && (errno == EAGAIN || errno == EINTR) { return }
        guard n > 0 else {
            fputs("[virgl] export socket closed by QEMU\n", stderr)
            disconnect()
            return
        }
        rxBuffer.append(contentsOf: buf[0..<n])
        while rxBuffer.count >= Self.replySize {
            var rep = Reply()
            withUnsafeMutableBytes(of: &rep) { dst in
                rxBuffer.withUnsafeBytes { src in
                    dst.copyMemory(from: UnsafeRawBufferPointer(rebasing: src[0..<Self.replySize]))
                }
            }
            rxBuffer.removeFirst(Self.replySize)
            guard rep.magic == Self.magic, !pending.isEmpty, pending[0].resId == rep.resId else {
                fputs("[virgl] export protocol error (res \(rep.resId)); reconnecting\n", stderr)
                disconnect()
                return
            }
            handle(rep, for: pending.removeFirst())
        }
    }

    // MARK: - Socket

    private func send(op: UInt32, resId: UInt32, completion: ((MTLTexture?) -> Void)?) -> Bool {
        if fd < 0 && !connect() { return false }
        var req = Request(magic: Self.magic, op: op, resId: resId, flags: 0)
        let ok = withUnsafeBytes(of: &req) { writeAll($0) }
        guard ok else {
            fputs("[virgl] export socket write failed (\(String(cString: strerror(errno)))); reconnecting later\n", stderr)
            disconnect()
            return false
        }
        pending.append(Pending(op: op, resId: resId,
                               sentAt: DispatchTime.now().uptimeNanoseconds,
                               completion: completion))
        maxInFlight = max(maxInFlight, pending.count)
        return true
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
        // Requests are 16 bytes: a full socket buffer means QEMU is wedged.
        var tv = timeval(tv_sec: 1, tv_usec: 0)
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var one: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK)
        fd = s
        let src = DispatchSource.makeReadSource(fileDescriptor: s, queue: .main)
        src.setEventHandler { [weak self] in self?.onReadable() }
        src.resume()
        readSource = src
        fputs("[virgl] connected to QEMU export socket \(socketPath)\n", stderr)
        return true
    }

    private func disconnect() {
        readSource?.cancel()
        readSource = nil
        if fd >= 0 { close(fd) }
        fd = -1
        rxBuffer.removeAll()
        entries.removeAll() // QEMU releases a client's surfaces when it goes away
        let failed = pending
        pending.removeAll()
        for p in failed { p.completion?(nil) }
    }

    private func writeAll(_ buf: UnsafeRawBufferPointer) -> Bool {
        var off = 0
        while off < buf.count {
            let n = write(fd, buf.baseAddress! + off, buf.count - off)
            if n < 0 && errno == EINTR { continue }
            if n < 0 && errno == EAGAIN {
                // non-blocking socket with a full buffer: wait for room (bounded)
                var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
                if poll(&pfd, 1, 1000) <= 0 { return false }
                continue
            }
            if n <= 0 { return false }
            off += n
        }
        return true
    }
}
