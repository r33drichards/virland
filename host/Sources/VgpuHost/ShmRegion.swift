import Foundation
import Metal
import CVgpuProtocol

/// Maps the QEMU ivshmem-plain backing file with MAP_SHARED and wraps the
/// Direct Buffer Pool region in a zero-copy MTLBuffer (bytesNoCopy).
final class ShmRegion {
    let path: String
    let totalSize: Int
    let fd: Int32
    let basePointer: UnsafeMutableRawPointer
    let directPoolOffset: Int
    let directPoolSize: Int
    let directPoolBuffer: MTLBuffer

    private let headerPtr: UnsafeMutablePointer<vgpu_shm_header>
    private let cmdRingPtr: UnsafeMutablePointer<vgpu_cmd>

    init(path: String, size: Int = Int(VGPU_SHM_DEFAULT_SIZE), device: MTLDevice) throws {
        self.path = path
        let pageSize = Int(getpagesize())
        let alignedTotal = (size + pageSize - 1) & ~(pageSize - 1)
        self.totalSize = alignedTotal

        let opened = open(path, O_RDWR | O_CREAT, 0o666)
        guard opened >= 0 else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno),
                          userInfo: [NSLocalizedDescriptionKey: "Failed to open ivshmem file at \(path)"])
        }
        self.fd = opened

        var st = stat()
        if fstat(opened, &st) == 0 && Int(st.st_size) < alignedTotal {
            if ftruncate(opened, off_t(alignedTotal)) != 0 {
                let err = errno
                close(opened)
                throw NSError(domain: NSPOSIXErrorDomain, code: Int(err),
                              userInfo: [NSLocalizedDescriptionKey: "Failed to resize ivshmem file to \(alignedTotal) bytes"])
            }
        }

        guard let mapped = mmap(nil, alignedTotal, PROT_READ | PROT_WRITE, MAP_SHARED, opened, 0),
              mapped != MAP_FAILED else {
            let err = errno
            close(opened)
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(err),
                          userInfo: [NSLocalizedDescriptionKey: "mmap(ivshmem) failed"])
        }
        self.basePointer = mapped

        let poolOff = Int(VGPU_SHM_POOL_OFFSET)
        let poolSz = (alignedTotal - poolOff) & ~(Int(VGPU_SHM_PAGE_ALIGN) - 1)
        self.directPoolOffset = poolOff
        self.directPoolSize = poolSz

        let poolBase = mapped.advanced(by: poolOff)
        guard let mtlBuf = device.makeBuffer(
            bytesNoCopy: poolBase,
            length: poolSz,
            options: .storageModeShared,
            deallocator: nil
        ) else {
            munmap(mapped, alignedTotal)
            close(opened)
            throw NSError(domain: "VgpuHost", code: -1,
                          userInfo: [NSLocalizedDescriptionKey: "MTLDevice.makeBuffer(bytesNoCopy:) failed for ivshmem pool (offset=0x\(String(poolOff, radix: 16)), size=\(poolSz), pageSize=\(pageSize))"])
        }
        self.directPoolBuffer = mtlBuf

        self.headerPtr = mapped.assumingMemoryBound(to: vgpu_shm_header.self)
        self.cmdRingPtr = mapped.advanced(by: Int(VGPU_SHM_CMD_RING_OFFSET))
            .assumingMemoryBound(to: vgpu_cmd.self)

        // Mark host ready if header already initialized by guest
        if vgpu_atomic_load_u64_acquire(&headerPtr.pointee.magic) == VGPU_SHM_MAGIC {
            let curFlags = vgpu_atomic_load_u32_acquire(&headerPtr.pointee.flags)
            vgpu_atomic_store_u32_release(&headerPtr.pointee.flags, curFlags | VGPU_SHM_FLAG_HOST_READY)
        }

        fputs("[shm] mapped \(path) (\(alignedTotal / (1024 * 1024)) MiB), zero-copy MTLBuffer pool=\(poolSz / (1024 * 1024)) MiB @ 0x\(String(poolOff, radix: 16))\n", stderr)
    }

    deinit {
        munmap(basePointer, totalSize)
        close(fd)
    }

    var isGuestInitialized: Bool {
        vgpu_atomic_load_u64_acquire(&headerPtr.pointee.magic) == VGPU_SHM_MAGIC
    }

    func loadCmdHead() -> UInt64 {
        vgpu_atomic_load_u64_acquire(&headerPtr.pointee.cmd_head)
    }

    func loadCmdTail() -> UInt64 {
        vgpu_atomic_load_u64_acquire(&headerPtr.pointee.cmd_tail)
    }

    func storeCmdTail(_ val: UInt64) {
        vgpu_atomic_store_u64_release(&headerPtr.pointee.cmd_tail, val)
    }

    func storeLastCompletedFence(_ fence: UInt64) {
        vgpu_atomic_store_u64_release(&headerPtr.pointee.last_completed_fence, fence)
    }

    func readCmd(at index: UInt64) -> vgpu_cmd {
        let slot = Int(index & UInt64(VGPU_SHM_CMD_RING_MASK))
        return cmdRingPtr[slot]
    }

    /// Converts an ivshmem BAR2 byte offset to a relative byte offset inside `directPoolBuffer`.
    func poolRelativeOffset(shmOffset: UInt64, byteLength: Int) -> Int? {
        let off = Int(shmOffset)
        guard off >= directPoolOffset else { return nil }
        let rel = off - directPoolOffset
        guard rel >= 0, byteLength >= 0, rel + byteLength <= directPoolSize else { return nil }
        return rel
    }
}
