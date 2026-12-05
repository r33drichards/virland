import Foundation
import CVgpuProtocol

/// Binary reader for little-endian Wayland wire protocol arguments.
struct WlReader {
    let data: Data
    var offset: Int

    init(data: Data, offset: Int = 0) {
        self.data = data
        self.offset = offset
    }

    var remaining: Int { data.count - offset }

    mutating func readU32() -> UInt32? {
        guard offset + 4 <= data.count else { return nil }
        let val = data.withUnsafeBytes { raw -> UInt32 in
            raw.loadUnaligned(fromByteOffset: offset, as: UInt32.self)
        }
        offset += 4
        return UInt32(littleEndian: val)
    }

    mutating func readI32() -> Int32? {
        guard let u = readU32() else { return nil }
        return Int32(bitPattern: u)
    }

    mutating func readString() -> String? {
        guard let len = readU32() else { return nil }
        let n = Int(len)
        let padded = (n + 3) & ~3
        guard offset + padded <= data.count else { return nil }
        let s = data.startIndex
        let str: String
        if n > 1 {
            let sub = data[(s + offset) ..< (s + offset + n - 1)]
            str = String(data: sub, encoding: .utf8) ?? ""
        } else {
            str = ""
        }
        offset += padded
        return str
    }

    mutating func readArray() -> Data? {
        guard let len = readU32() else { return nil }
        let n = Int(len)
        let padded = (n + 3) & ~3
        guard offset + padded <= data.count else { return nil }
        let s = data.startIndex
        let sub = data[(s + offset) ..< (s + offset + n)]
        offset += padded
        return Data(sub)
    }
}

/// Binary builder for little-endian Wayland wire protocol events.
struct WlWriter {
    private(set) var data = Data()

    mutating func appendU32(_ v: UInt32) {
        var le = v.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    mutating func appendI32(_ v: Int32) {
        appendU32(UInt32(bitPattern: v))
    }

    mutating func appendFixed(_ v: Double) {
        appendI32(Int32(v * 256.0))
    }

    mutating func appendString(_ s: String) {
        var bytes = Array(s.utf8)
        bytes.append(0)
        appendU32(UInt32(bytes.count))
        data.append(contentsOf: bytes)
        let pad = (4 - (bytes.count & 3)) & 3
        if pad > 0 {
            data.append(contentsOf: repeatElement(UInt8(0), count: pad))
        }
    }

    mutating func appendArray(_ arr: [UInt32]) {
        let byteLen = arr.count * 4
        appendU32(UInt32(byteLen))
        for x in arr {
            appendU32(x)
        }
    }

    /// wl_array of raw bytes (padded to 4).
    mutating func appendArrayBytes(_ bytes: [UInt8]) {
        appendU32(UInt32(bytes.count))
        data.append(contentsOf: bytes)
        let pad = (4 - (bytes.count & 3)) & 3
        if pad > 0 {
            data.append(contentsOf: repeatElement(UInt8(0), count: pad))
        }
    }

    static func encodeMessage(objectId: UInt32, opcode: UInt16, body: (inout WlWriter) -> Void = { _ in }) -> Data {
        var bodyWriter = WlWriter()
        body(&bodyWriter)
        let totalSize = 8 + bodyWriter.data.count
        var out = WlWriter()
        out.appendU32(objectId)
        out.appendU32((UInt32(totalSize) << 16) | UInt32(opcode))
        out.data.append(bodyWriter.data)
        return out.data
    }
}

enum HostOob {
    case shmDirect(vgpu_oob_shm_direct_ref)
    case dmabufHost(vgpu_oob_dmabuf_host_ref)
    case inlineBlob(Data)
}

enum WaylandWireCodec {
    static func decodePacket(_ payload: Data) -> (wire: Data, oobs: [HostOob])? {
        let whSize = MemoryLayout<vgpu_wl_wire_header>.size
        guard payload.count >= whSize else { return nil }

        let wh = payload.withUnsafeBytes { raw in
            raw.loadUnaligned(fromByteOffset: 0, as: vgpu_wl_wire_header.self)
        }
        var pos = whSize
        let wireLen = Int(wh.wire_len)
        guard pos + wireLen <= payload.count else { return nil }
        let base = payload.startIndex
        let wire = Data(payload[(base + pos) ..< (base + pos + wireLen)])
        pos += wireLen

        var oobs: [HostOob] = []
        let ohSize = MemoryLayout<vgpu_oob_header>.size
        for _ in 0 ..< wh.oob_count {
            guard pos + ohSize <= payload.count else { break }
            let oh = payload.withUnsafeBytes { raw in
                raw.loadUnaligned(fromByteOffset: pos, as: vgpu_oob_header.self)
            }
            pos += ohSize
            let olen = Int(oh.length)
            guard pos + olen <= payload.count else { break }

            switch oh.type {
            case UInt32(VGPU_OOB_SHM_DIRECT_REF.rawValue):
                if olen >= MemoryLayout<vgpu_oob_shm_direct_ref>.size {
                    let ref = payload.withUnsafeBytes { raw in
                        raw.loadUnaligned(fromByteOffset: pos, as: vgpu_oob_shm_direct_ref.self)
                    }
                    oobs.append(.shmDirect(ref))
                }
            case UInt32(VGPU_OOB_DMABUF_HOST_REF.rawValue):
                if olen >= MemoryLayout<vgpu_oob_dmabuf_host_ref>.size {
                    let ref = payload.withUnsafeBytes { raw in
                        raw.loadUnaligned(fromByteOffset: pos, as: vgpu_oob_dmabuf_host_ref.self)
                    }
                    oobs.append(.dmabufHost(ref))
                }
            case UInt32(VGPU_OOB_INLINE_BLOB.rawValue):
                let bHdrSize = MemoryLayout<vgpu_oob_inline_blob>.size
                if olen >= bHdrSize {
                    let bh = payload.withUnsafeBytes { raw in
                        raw.loadUnaligned(fromByteOffset: pos, as: vgpu_oob_inline_blob.self)
                    }
                    let bsz = Int(bh.size)
                    if bHdrSize + bsz <= olen {
                        oobs.append(.inlineBlob(Data(payload[(base + pos + bHdrSize) ..< (base + pos + bHdrSize + bsz)])))
                    }
                }
            default:
                break
            }
            pos += olen
        }
        return (wire, oobs)
    }

    static func encodePacket(wire: Data, inlineBlobs: [Data] = []) -> Data {
        var out = Data()
        var wh = vgpu_wl_wire_header(wire_len: UInt32(wire.count), oob_count: UInt32(inlineBlobs.count))
        withUnsafeBytes(of: &wh) { out.append(contentsOf: $0) }
        out.append(wire)

        for blob in inlineBlobs {
            let bHdrSize = MemoryLayout<vgpu_oob_inline_blob>.size
            var oh = vgpu_oob_header(
                type: UInt32(VGPU_OOB_INLINE_BLOB.rawValue),
                length: UInt32(bHdrSize + blob.count)
            )
            var bh = vgpu_oob_inline_blob(size: UInt32(blob.count), flags: 0)
            withUnsafeBytes(of: &oh) { out.append(contentsOf: $0) }
            withUnsafeBytes(of: &bh) { out.append(contentsOf: $0) }
            out.append(blob)
        }
        return out
    }
}
