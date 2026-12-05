import Foundation
import Metal
import QuartzCore
import CVgpuProtocol

final class GpuResource {
    let id: UInt64
    let texture: MTLTexture
    let width: Int
    let height: Int
    let format: UInt32
    var latestFence: UInt64 = 0
    var customEvent: MTLSharedEvent?
    var backingHeap: MTLHeap?

    init(id: UInt64, texture: MTLTexture, width: Int, height: Int, format: UInt32, backingHeap: MTLHeap? = nil) {
        self.id = id
        self.texture = texture
        self.width = width
        self.height = height
        self.format = format
        self.backingHeap = backingHeap
    }
}

private let kMetalShaderSource = """
#include <metal_stdlib>
using namespace metal;

struct PresentOut {
    float4 position [[position]];
    float2 uv;
};

vertex PresentOut presentVertex(uint vid [[vertex_id]]) {
    constexpr float2 pos[3] = {
        float2(-1.0, -1.0),
        float2( 3.0, -1.0),
        float2(-1.0,  3.0)
    };
    constexpr float2 uv[3] = {
        float2(0.0, 1.0),
        float2(2.0, 1.0),
        float2(0.0, -1.0)
    };
    PresentOut out;
    out.position = float4(pos[vid], 0.0, 1.0);
    out.uv = uv[vid];
    return out;
}

struct PresentParams {
    uint forceOpaque;
    uint swapRB;
    float scaleX;
    float scaleY;
};

fragment float4 presentFragment(PresentOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                constant PresentParams& params [[buffer(0)]]) {
    float2 uv = float2(in.uv.x * params.scaleX, in.uv.y * params.scaleY);
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0) {
        return params.forceOpaque != 0 ? float4(0.12, 0.12, 0.12, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
    }
    constexpr sampler s(mag_filter::linear, min_filter::linear,
                        address::clamp_to_edge);
    float4 c = tex.sample(s, uv);
    if (params.swapRB != 0) {
        c = float4(c.b, c.g, c.r, c.a);
    }
    if (params.forceOpaque != 0) {
        c.a = 1.0;
    }
    return c;
}

struct TestPatternUniforms {
    float angle;
    float time;
    float aspect;
    uint  patternType;
};

struct TriOut {
    float4 position [[position]];
    float4 color;
};

vertex TriOut testBgVertex(uint vid [[vertex_id]]) {
    constexpr float2 pos[3] = {
        float2(-1.0, -1.0),
        float2( 3.0, -1.0),
        float2(-1.0,  3.0)
    };
    TriOut out;
    out.position = float4(pos[vid], 0.0, 1.0);
    out.color = float4(pos[vid] * 0.5 + 0.5, 0.0, 1.0);
    return out;
}

fragment float4 testBgFragment(TriOut in [[stage_in]],
                               constant TestPatternUniforms& u [[buffer(0)]]) {
    float2 uv = in.color.xy;
    float wave = 0.5 + 0.5 * sin(u.time * 1.4 + uv.x * 3.14159);
    float3 topCol = float3(0.06, 0.10, 0.22);
    float3 botCol = float3(0.14 + 0.08 * wave, 0.08, 0.28);
    float3 col = mix(botCol, topCol, uv.y);

    // Subtle grid to verify crisp HiDPI zero-copy Metal rendering
    float2 grid = abs(fract(uv * 12.0 - 0.5) - 0.5) / fwidth(uv * 12.0);
    float line = 1.0 - min(min(grid.x, grid.y), 1.0);
    col += float3(0.08, 0.14, 0.22) * line * 0.45;
    return float4(col, 1.0);
}

vertex TriOut testTriVertex(uint vid [[vertex_id]],
                            constant TestPatternUniforms& u [[buffer(0)]]) {
    constexpr float2 basePos[3] = {
        float2( 0.0,   0.62),
        float2(-0.56, -0.42),
        float2( 0.56, -0.42)
    };
    constexpr float4 baseCol[3] = {
        float4(1.0, 0.22, 0.36, 1.0),
        float4(0.18, 0.92, 0.54, 1.0),
        float4(0.22, 0.56, 1.0,  1.0)
    };
    float c = cos(u.angle);
    float s = sin(u.angle);
    float2 p = basePos[vid];
    float2 r = float2(p.x * c - p.y * s, p.x * s + p.y * c);
    if (u.aspect > 1.0) {
        r.x /= u.aspect;
    } else if (u.aspect > 0.0) {
        r.y *= u.aspect;
    }
    TriOut out;
    out.position = float4(r, 0.0, 1.0);
    out.color = baseCol[vid];
    return out;
}

fragment float4 testTriFragment(TriOut in [[stage_in]]) {
    return in.color;
}
"""

struct PresentParams {
    var forceOpaque: UInt32
    var swapRB: UInt32
    var scaleX: Float
    var scaleY: Float
}

struct TestPatternUniforms {
    var angle: Float
    var time: Float
    var aspect: Float
    var patternType: UInt32
}

/// Unified GPU Host + Metal Presentation engine sharing a single MTLDevice
/// and MTLSharedEvent for zero-copy dma-buf and ivshmem presentation.
final class GpuHost {
    let device: MTLDevice
    let gpuCommandQueue: MTLCommandQueue
    let presentCommandQueue: MTLCommandQueue
    let sharedEvent: MTLSharedEvent
    let shm: ShmRegion

    private let presentPipeline: MTLRenderPipelineState
    private let bgPipeline: MTLRenderPipelineState
    private let triPipeline: MTLRenderPipelineState

    private let ringQueue = DispatchQueue(label: "org.vgpu.gpu-host")
    private let resourceLock = NSLock()
    private var resources: [UInt64: GpuResource] = [:]

    var verbose = false

    init(shm: ShmRegion, device: MTLDevice) throws {
        self.device = device
        self.shm = shm

        guard let gpuQ = device.makeCommandQueue(),
              let presQ = device.makeCommandQueue(),
              let evt = device.makeSharedEvent() else {
            throw NSError(domain: "VgpuHost", code: -2,
                          userInfo: [NSLocalizedDescriptionKey: "Failed to create Metal queues/event"])
        }
        self.gpuCommandQueue = gpuQ
        self.presentCommandQueue = presQ
        self.sharedEvent = evt

        let library = try device.makeLibrary(source: kMetalShaderSource, options: nil)

        func makePipe(vert: String, frag: String) throws -> MTLRenderPipelineState {
            let desc = MTLRenderPipelineDescriptor()
            desc.vertexFunction = library.makeFunction(name: vert)
            desc.fragmentFunction = library.makeFunction(name: frag)
            desc.colorAttachments[0].pixelFormat = .bgra8Unorm
            return try device.makeRenderPipelineState(descriptor: desc)
        }

        self.presentPipeline = try makePipe(vert: "presentVertex", frag: "presentFragment")
        self.bgPipeline = try makePipe(vert: "testBgVertex", frag: "testBgFragment")
        self.triPipeline = try makePipe(vert: "testTriVertex", frag: "testTriFragment")
    }

    static func metalPixelFormat(forDrmFormat fmt: UInt32) -> MTLPixelFormat {
        switch fmt {
        case VGPU_FORMAT_XRGB8888, VGPU_FORMAT_ARGB8888:
            return .bgra8Unorm
        case VGPU_FORMAT_XBGR8888, VGPU_FORMAT_ABGR8888:
            return .rgba8Unorm
        default:
            return .bgra8Unorm
        }
    }

    static func isOpaqueFormat(_ fmt: UInt32) -> Bool {
        // Wayland WL_SHM_FORMAT_XRGB8888 == 1, DRM_FORMAT_XRGB8888 / XBGR8888
        return fmt == 1 || fmt == VGPU_FORMAT_XRGB8888 || fmt == VGPU_FORMAT_XBGR8888
    }

    func registerExternalTexture(id: UInt64, texture: MTLTexture, width: Int, height: Int, format: UInt32, backingHeap: MTLHeap? = nil) {
        let res = GpuResource(id: id, texture: texture, width: width, height: height, format: format, backingHeap: backingHeap)
        resourceLock.lock()
        resources[id] = res
        resourceLock.unlock()
    }

    func unregisterExternalTexture(id: UInt64) {
        resourceLock.lock()
        resources.removeValue(forKey: id)
        resourceLock.unlock()
    }

    func updateExternalFence(id: UInt64, event: MTLSharedEvent?, fence: UInt64) {
        resourceLock.lock()
        if let res = resources[id] {
            res.customEvent = event
            res.latestFence = fence
        }
        resourceLock.unlock()
    }

    func lookupResource(_ id: UInt64) -> (texture: MTLTexture, fence: UInt64, format: UInt32, customEvent: MTLSharedEvent?)? {
        resourceLock.lock()
        defer { resourceLock.unlock() }
        guard let res = resources[id] else { return nil }
        return (res.texture, res.latestFence, res.format, res.customEvent)
    }

    /// Synchronously drains all pending GPU commands in the ivshmem ring and
    /// submits Metal work to gpuCommandQueue so subsequent Wayland commits see
    /// created textures and signaled MTLEvent fences immediately.
    func drainCommandRing(onFenceComplete: @escaping (UInt64, UInt64) -> Void) {
        ringQueue.sync {
            guard shm.isGuestInitialized else { return }

            let head = shm.loadCmdHead()
            var tail = shm.loadCmdTail()
            if tail >= head { return }

            while tail < head {
                let cmd = shm.readCmd(at: tail)
                executeCommand(cmd, onFenceComplete: onFenceComplete)
                tail &+= 1
            }
            shm.storeCmdTail(tail)
        }
    }

    private func executeCommand(_ cmd: vgpu_cmd,
                                onFenceComplete: @escaping (UInt64, UInt64) -> Void) {
        switch cmd.opcode {
        case UInt32(VGPU_CMD_NOP.rawValue):
            break

        case UInt32(VGPU_CMD_CREATE_RESOURCE.rawValue):
            let cr = cmd.payload.create_resource
            let w = max(1, Int(cr.width))
            let h = max(1, Int(cr.height))
            let pxFmt = Self.metalPixelFormat(forDrmFormat: cr.format)

            let desc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: pxFmt,
                width: w,
                height: h,
                mipmapped: false
            )
            desc.storageMode = .private
            desc.usage = [.renderTarget, .shaderRead]

            guard let tex = device.makeTexture(descriptor: desc) else {
                fputs("[gpu] failed to allocate MTLTexture id=\(cmd.host_resource_id) \(w)x\(h)\n", stderr)
                return
            }
            let res = GpuResource(id: cmd.host_resource_id, texture: tex, width: w, height: h, format: cr.format)
            resourceLock.lock()
            resources[cmd.host_resource_id] = res
            resourceLock.unlock()
            if verbose {
                fputs("[gpu] CREATE_RESOURCE id=\(cmd.host_resource_id) \(w)x\(h) fmt=0x\(String(cr.format, radix: 16))\n", stderr)
            }

        case UInt32(VGPU_CMD_DESTROY_RESOURCE.rawValue):
            resourceLock.lock()
            let removed = resources.removeValue(forKey: cmd.host_resource_id)
            resourceLock.unlock()
            if verbose && removed != nil {
                fputs("[gpu] DESTROY_RESOURCE id=\(cmd.host_resource_id)\n", stderr)
            }

        case UInt32(VGPU_CMD_RENDER_TEST_PATTERN.rawValue):
            let rt = cmd.payload.render_test
            resourceLock.lock()
            let res = resources[cmd.host_resource_id]
            resourceLock.unlock()
            guard let res = res else {
                fputs("[gpu] RENDER_TEST_PATTERN unknown resource id=\(cmd.host_resource_id)\n", stderr)
                return
            }
            encodeTestPattern(resource: res,
                              frameIndex: rt.frame_index,
                              patternType: rt.pattern_type,
                              fenceId: cmd.fence_id,
                              onFenceComplete: onFenceComplete)

        case UInt32(VGPU_CMD_SIGNAL_FENCE.rawValue):
            guard cmd.fence_id != 0,
                  let cb = gpuCommandQueue.makeCommandBuffer() else { return }
            cb.encodeSignalEvent(sharedEvent, value: cmd.fence_id)
            if cmd.host_resource_id != 0 {
                resourceLock.lock()
                resources[cmd.host_resource_id]?.latestFence = cmd.fence_id
                resourceLock.unlock()
            }
            let fid = cmd.fence_id
            let rid = cmd.host_resource_id
            cb.addCompletedHandler { [weak self] _ in
                self?.shm.storeLastCompletedFence(fid)
                onFenceComplete(fid, rid)
            }
            cb.commit()

        default:
            fputs("[gpu] unknown opcode \(cmd.opcode)\n", stderr)
        }
    }

    private func encodeTestPattern(resource: GpuResource,
                                   frameIndex: UInt32,
                                   patternType: UInt32,
                                   fenceId: UInt64,
                                   onFenceComplete: @escaping (UInt64, UInt64) -> Void) {
        guard let cb = gpuCommandQueue.makeCommandBuffer() else { return }

        let rpd = MTLRenderPassDescriptor()
        rpd.colorAttachments[0].texture = resource.texture
        rpd.colorAttachments[0].loadAction = .clear
        rpd.colorAttachments[0].storeAction = .store
        rpd.colorAttachments[0].clearColor = MTLClearColor(red: 0.08, green: 0.10, blue: 0.18, alpha: 1.0)

        var uniforms = TestPatternUniforms(
            angle: Float(frameIndex) * 0.035,
            time: Float(frameIndex) * (1.0 / 60.0),
            aspect: Float(resource.width) / Float(max(1, resource.height)),
            patternType: patternType
        )

        if let enc = cb.makeRenderCommandEncoder(descriptor: rpd) {
            enc.setViewport(MTLViewport(originX: 0, originY: 0,
                                        width: Double(resource.width),
                                        height: Double(resource.height),
                                        znear: 0, zfar: 1))
            // Animated gradient + grid background
            enc.setRenderPipelineState(bgPipeline)
            enc.setFragmentBytes(&uniforms, length: MemoryLayout<TestPatternUniforms>.stride, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)

            // Rotating RGB triangle
            enc.setRenderPipelineState(triPipeline)
            enc.setVertexBytes(&uniforms, length: MemoryLayout<TestPatternUniforms>.stride, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
        }

        if fenceId != 0 {
            cb.encodeSignalEvent(sharedEvent, value: fenceId)
            resourceLock.lock()
            resource.latestFence = fenceId
            resourceLock.unlock()

            let rid = resource.id
            cb.addCompletedHandler { [weak self] _ in
                self?.shm.storeLastCompletedFence(fenceId)
                onFenceComplete(fenceId, rid)
            }
        }
        cb.commit()
    }

    /// Presents an ivshmem wl_shm buffer directly from the zero-copy MTLBuffer
    /// onto the target CAMetalLayer drawable (pinned 1:1 to top-left without stretching).
    func presentShm(layer: CAMetalLayer,
                    shmOffset: UInt64,
                    width: Int,
                    height: Int,
                    stride: Int,
                    bufferScale: Int,
                    wlShmFormat: UInt32,
                    stagingTexture: inout MTLTexture?,
                    onCompleted: @escaping () -> Void) {
        guard width > 0, height > 0, stride >= width * 4 else {
            onCompleted()
            return
        }
        vgpu_memory_barrier_acquire()

        let byteLen = stride * height
        guard let relOffset = shm.poolRelativeOffset(shmOffset: shmOffset, byteLength: byteLen) else {
            fputs("[present] SHM offset out of pool bounds: 0x\(String(shmOffset, radix: 16)) len=\(byteLen)\n", stderr)
            onCompleted()
            return
        }

        guard let drawable = layer.nextDrawable(),
              let cb = presentCommandQueue.makeCommandBuffer() else {
            onCompleted()
            return
        }

        let alignment = device.minimumLinearTextureAlignment(for: .bgra8Unorm)
        let sourceTex: MTLTexture

        if relOffset % alignment == 0 && stride % alignment == 0 {
            // True zero-copy linear texture aliasing the ivshmem MTLBuffer directly!
            let desc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .bgra8Unorm,
                width: width,
                height: height,
                mipmapped: false
            )
            desc.storageMode = .shared
            desc.usage = .shaderRead
            if let directTex = shm.directPoolBuffer.makeTexture(
                descriptor: desc,
                offset: relOffset,
                bytesPerRow: stride
            ) {
                sourceTex = directTex
            } else {
                onCompleted()
                return
            }
        } else {
            // Unaligned stride fallback (e.g. odd width during live resize):
            // zero-CPU-copy GPU blit from directPoolBuffer into private staging texture.
            if stagingTexture == nil || stagingTexture!.width != width || stagingTexture!.height != height {
                let desc = MTLTextureDescriptor.texture2DDescriptor(
                    pixelFormat: .bgra8Unorm,
                    width: width,
                    height: height,
                    mipmapped: false
                )
                desc.storageMode = .private
                desc.usage = .shaderRead
                stagingTexture = device.makeTexture(descriptor: desc)
            }
            guard let dst = stagingTexture,
                  let blit = cb.makeBlitCommandEncoder() else {
                onCompleted()
                return
            }
            blit.copy(from: shm.directPoolBuffer,
                      sourceOffset: relOffset,
                      sourceBytesPerRow: stride,
                      sourceBytesPerImage: byteLen,
                      sourceSize: MTLSize(width: width, height: height, depth: 1),
                      to: dst,
                      destinationSlice: 0,
                      destinationLevel: 0,
                      destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0))
            blit.endEncoding()
            sourceTex = dst
        }

        let dstScale = max(1.0, Float(layer.contentsScale))
        let srcLogicalW = Float(max(1, width)) / Float(max(1, bufferScale))
        let srcLogicalH = Float(max(1, height)) / Float(max(1, bufferScale))
        let dstLogicalW = Float(drawable.texture.width) / dstScale
        let dstLogicalH = Float(drawable.texture.height) / dstScale

        encodePresentQuad(commandBuffer: cb,
                          source: sourceTex,
                          drawable: drawable,
                          forceOpaque: Self.isOpaqueFormat(wlShmFormat),
                          swapRB: false,
                          scaleX: dstLogicalW / srcLogicalW,
                          scaleY: dstLogicalH / srcLogicalH)
        cb.addCompletedHandler { _ in onCompleted() }
        if layer.presentsWithTransaction {
            cb.commit()
            cb.waitUntilScheduled()
            drawable.present()
        } else {
            cb.present(drawable)
            cb.commit()
        }
    }

    /// Presents a Host GPU MTLTexture (referenced by dma-buf host_resource_id)
    /// onto the CAMetalLayer drawable (pinned 1:1 to top-left without stretching).
    func presentDmabuf(layer: CAMetalLayer,
                       hostResourceId: UInt64,
                       bufferScale: Int,
                       drmFormat: UInt32,
                       onCompleted: @escaping () -> Void) {
        guard let res = lookupResource(hostResourceId) else {
            fputs("[present] unknown host_resource_id=\(hostResourceId)\n", stderr)
            onCompleted()
            return
        }
        presentTexture(layer: layer, texture: res.texture, bufferScale: bufferScale,
                       drmFormat: drmFormat,
                       waitEvent: res.fence > 0 ? (res.customEvent ?? sharedEvent) : nil,
                       waitValue: res.fence, onCompleted: onCompleted)
    }

    /// Presents any MTLTexture (e.g. an IOSurface exported by QEMU for a virgl
    /// buffer) onto the layer, pinned 1:1 to the top-left like presentDmabuf.
    ///
    /// With `queue`, the work (which can block in nextDrawable until the
    /// display hands a drawable back) runs on that serial queue and this
    /// returns at once; except while the layer presents with a transaction
    /// (live resize), which must happen on the main thread: then the queue is
    /// drained first, so frames stay in order.
    func presentTexture(layer: CAMetalLayer,
                        texture: MTLTexture,
                        bufferScale: Int,
                        drmFormat: UInt32,
                        waitEvent: MTLEvent? = nil,
                        waitValue: UInt64 = 0,
                        queue: DispatchQueue? = nil,
                        onCompleted: @escaping () -> Void) {
        if let queue = queue {
            if layer.presentsWithTransaction {
                queue.sync {}
            } else {
                queue.async {
                    self.presentTexture(layer: layer, texture: texture, bufferScale: bufferScale,
                                        drmFormat: drmFormat, waitEvent: waitEvent,
                                        waitValue: waitValue, onCompleted: onCompleted)
                }
                return
            }
        }
        guard let drawable = layer.nextDrawable(),
              let cb = presentCommandQueue.makeCommandBuffer() else {
            onCompleted()
            return
        }

        if let ev = waitEvent {
            cb.encodeWaitForEvent(ev, value: waitValue)
        }

        let dstScale = max(1.0, Float(layer.contentsScale))
        let srcLogicalW = Float(max(1, texture.width)) / Float(max(1, bufferScale))
        let srcLogicalH = Float(max(1, texture.height)) / Float(max(1, bufferScale))
        let dstLogicalW = Float(drawable.texture.width) / dstScale
        let dstLogicalH = Float(drawable.texture.height) / dstScale

        encodePresentQuad(commandBuffer: cb,
                          source: texture,
                          drawable: drawable,
                          forceOpaque: Self.isOpaqueFormat(drmFormat),
                          swapRB: false,
                          scaleX: dstLogicalW / srcLogicalW,
                          scaleY: dstLogicalH / srcLogicalH)
        cb.addCompletedHandler { _ in onCompleted() }
        if layer.presentsWithTransaction {
            cb.commit()
            cb.waitUntilScheduled()
            drawable.present()
        } else {
            cb.present(drawable)
            cb.commit()
        }
    }

    private func encodePresentQuad(commandBuffer: MTLCommandBuffer,
                                   source: MTLTexture,
                                   drawable: CAMetalDrawable,
                                   forceOpaque: Bool,
                                   swapRB: Bool,
                                   scaleX: Float,
                                   scaleY: Float) {
        let rpd = MTLRenderPassDescriptor()
        rpd.colorAttachments[0].texture = drawable.texture
        rpd.colorAttachments[0].loadAction = .dontCare
        rpd.colorAttachments[0].storeAction = .store

        var params = PresentParams(
            forceOpaque: forceOpaque ? 1 : 0,
            swapRB: swapRB ? 1 : 0,
            scaleX: scaleX,
            scaleY: scaleY
        )

        if let enc = commandBuffer.makeRenderCommandEncoder(descriptor: rpd) {
            enc.setRenderPipelineState(presentPipeline)
            enc.setFragmentTexture(source, index: 0)
            enc.setFragmentBytes(&params, length: MemoryLayout<PresentParams>.stride, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
        }
    }
}
