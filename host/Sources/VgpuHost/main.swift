import AppKit
import Foundation
import Metal
import CVgpuProtocol
import CVgpuVulkan

private func printUsage() {
    fputs("""
    Usage: virland-host [options]
    Options:
      --shm <path>           Path to shared memory backing file (default: /tmp/vgpu_shm.bin)
      --shm-size-mb <N>      Size of shared memory file in MiB (default: 256)
      --connect-unix <path>  Connect to QEMU chardev Unix socket (default: /tmp/vgpu_ctrl.sock)
      --listen-unix <path>   Listen as Unix socket server at <path>
      --listen-tcp <port>    Listen as TCP server on 0.0.0.0:<port>
      --vk-icd <path>        Override host Vulkan ICD path (default: KosmicKrisp -> MoltenVK)
      --virgl-export <path>  QEMU virtio-gpu-gl iosurface-export socket: show guest GL
                             (Mesa virgl) windows by copying their buffers out of QEMU
      -v, --verbose          Enable verbose protocol logging
    \n
    """, stderr)
}

final class VulkanBridgeBox {
    let gpuHost: GpuHost
    let control: ControlServer
    init(gpuHost: GpuHost, control: ControlServer) {
        self.gpuHost = gpuHost
        self.control = control
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    private let shmPath: String
    private let shmSizeBytes: Int
    private let endpoint: ControlEndpoint
    private let vkIcdPath: String?
    private let virglExportPath: String?
    private let verbose: Bool

    private var shmRegion: ShmRegion?
    private var gpuHost: GpuHost?
    private var controlServer: ControlServer?
    private var compositor: WaylandCompositor?
    private var vkBridgeBox: VulkanBridgeBox?
    private var vkEngine: OpaquePointer?

    init(shmPath: String, shmSizeBytes: Int, endpoint: ControlEndpoint, vkIcdPath: String?,
         virglExportPath: String?, verbose: Bool) {
        self.shmPath = shmPath
        self.shmSizeBytes = shmSizeBytes
        self.endpoint = endpoint
        self.vkIcdPath = vkIcdPath
        self.virglExportPath = virglExportPath
        self.verbose = verbose
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        guard let device = MTLCreateSystemDefaultDevice() else {
            fputs("[host] ERROR: No Metal GPU device available.\n", stderr)
            NSApp.terminate(nil)
            return
        }
        fputs("[host] Unified Metal Device: \(device.name)\n", stderr)

        do {
            let shm = try ShmRegion(path: shmPath, size: shmSizeBytes, device: device)
            let gpu = try GpuHost(shm: shm, device: device)
            gpu.verbose = verbose

            let ctrl = ControlServer(endpoint: endpoint)
            let comp = WaylandCompositor(gpuHost: gpu, control: ctrl)
            comp.verbose = verbose
            if let path = virglExportPath {
                let vx = VirglExport(socketPath: path, device: device)
                vx.verbose = verbose
                comp.virglExport = vx
                fputs("[host] virgl GL path enabled via \(path)\n", stderr)
            }

            let box = VulkanBridgeBox(gpuHost: gpu, control: ctrl)
            self.vkBridgeBox = box

            var cbs = vgpu_vk_engine_callbacks(
                ctx: Unmanaged.passUnretained(box).toOpaque(),
                register_texture: { ctxPtr, resId, mtlTexPtr, w, h, drmFmt in
                    guard let ctxPtr = ctxPtr, let mtlTexPtr = mtlTexPtr else { return }
                    let b = Unmanaged<VulkanBridgeBox>.fromOpaque(ctxPtr).takeUnretainedValue()
                    let obj = Unmanaged<AnyObject>.fromOpaque(mtlTexPtr).takeUnretainedValue()
                    if let tex = obj as? MTLTexture {
                        b.gpuHost.registerExternalTexture(id: resId, texture: tex,
                                                          width: Int(w), height: Int(h), format: drmFmt)
                    } else if let heap = obj as? MTLHeap {
                        let td = MTLTextureDescriptor.texture2DDescriptor(
                            pixelFormat: GpuHost.metalPixelFormat(forDrmFormat: drmFmt),
                            width: max(1, Int(w)),
                            height: max(1, Int(h)),
                            mipmapped: false
                        )
                        td.resourceOptions = heap.resourceOptions
                        td.usage = [.renderTarget, .shaderRead, .shaderWrite, .pixelFormatView]
                        if let aliased = heap.makeTexture(descriptor: td, offset: 0) {
                            b.gpuHost.registerExternalTexture(id: resId, texture: aliased,
                                                              width: Int(w), height: Int(h),
                                                              format: drmFmt, backingHeap: heap)
                        } else {
                            fputs("[vk] ERROR: heap.makeTexture(offset:0) failed for resId=\(resId) \(w)x\(h)\n", stderr)
                        }
                    }
                },
                unregister_texture: { ctxPtr, resId in
                    guard let ctxPtr = ctxPtr else { return }
                    let b = Unmanaged<VulkanBridgeBox>.fromOpaque(ctxPtr).takeUnretainedValue()
                    b.gpuHost.unregisterExternalTexture(id: resId)
                },
                update_fence: { ctxPtr, resId, evtPtr, fenceVal in
                    guard let ctxPtr = ctxPtr else { return }
                    let b = Unmanaged<VulkanBridgeBox>.fromOpaque(ctxPtr).takeUnretainedValue()
                    var evt: MTLSharedEvent? = nil
                    if let evtPtr = evtPtr {
                        evt = Unmanaged<AnyObject>.fromOpaque(evtPtr).takeUnretainedValue() as? MTLSharedEvent
                    }
                    b.gpuHost.updateExternalFence(id: resId, event: evt, fence: fenceVal)
                },
                send_reply: { ctxPtr, clientId, dataPtr, len in
                    guard let ctxPtr = ctxPtr, let dataPtr = dataPtr else { return }
                    let b = Unmanaged<VulkanBridgeBox>.fromOpaque(ctxPtr).takeUnretainedValue()
                    let payload = Data(bytes: dataPtr, count: Int(len))
                    b.control.sendFrame(type: VGPU_MSG_VK_REPLY, clientId: clientId, payload: payload)
                }
            )

            let engine: OpaquePointer? = {
                if let p = vkIcdPath {
                    return p.withCString { cs in
                        vgpu_vk_engine_create(shm.basePointer, shm.totalSize, cs, &cbs, verbose ? 1 : 0)
                    }
                } else {
                    return vgpu_vk_engine_create(shm.basePointer, shm.totalSize, nil, &cbs, verbose ? 1 : 0)
                }
            }()
            self.vkEngine = engine

            ctrl.onMessage = { [weak self, weak gpu, weak comp, weak ctrl] hdr, payload in
                guard let self = self, let gpu = gpu, let comp = comp, let ctrl = ctrl else { return }
                switch hdr.type {
                case UInt32(VGPU_MSG_HELLO.rawValue):
                    var reply = vgpu_msg_hello(
                        protocol_version: VGPU_SHM_VERSION,
                        flags: VGPU_SHM_FLAG_HOST_READY,
                        shm_size: UInt64(shm.totalSize)
                    )
                    let data = withUnsafeBytes(of: &reply) { Data($0) }
                    ctrl.sendFrame(type: VGPU_MSG_HELLO, clientId: 0, payload: data)
                    fputs("[host] guest HELLO handshake complete\n", stderr)

                case UInt32(VGPU_MSG_GPU_DOORBELL.rawValue):
                    gpu.drainCommandRing { fenceId, resourceId in
                        var fc = vgpu_msg_fence_complete(
                            fence_id: fenceId,
                            host_resource_id: resourceId
                        )
                        let data = withUnsafeBytes(of: &fc) { Data($0) }
                        ctrl.sendFrame(type: VGPU_MSG_GPU_FENCE_COMPLETE, clientId: 0, payload: data)
                    }

                case UInt32(VGPU_MSG_CLIENT_CONNECT.rawValue):
                    DispatchQueue.main.async {
                        comp.handleClientConnect(clientId: hdr.client_id)
                    }

                case UInt32(VGPU_MSG_CLIENT_DISCONNECT.rawValue):
                    DispatchQueue.main.async {
                        comp.handleClientDisconnect(clientId: hdr.client_id)
                    }

                case UInt32(VGPU_MSG_WAYLAND_WIRE.rawValue):
                    DispatchQueue.main.async {
                        comp.handleWaylandWire(clientId: hdr.client_id, payload: payload)
                    }

                case UInt32(VGPU_MSG_VK_CONNECT.rawValue):
                    if let eng = self.vkEngine {
                        vgpu_vk_engine_client_connect(eng, hdr.client_id)
                    }

                case UInt32(VGPU_MSG_VK_DISCONNECT.rawValue):
                    if let eng = self.vkEngine {
                        vgpu_vk_engine_client_disconnect(eng, hdr.client_id)
                    }

                case UInt32(VGPU_MSG_VK_CALL.rawValue):
                    if let eng = self.vkEngine {
                        payload.withUnsafeBytes { raw in
                            if let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) {
                                vgpu_vk_engine_handle_call(eng, hdr.client_id, base, UInt32(payload.count))
                            }
                        }
                    }

                default:
                    fputs("[host] unknown control msg type=\(hdr.type)\n", stderr)
                }
            }

            ctrl.onDisconnect = { [weak comp] in
                DispatchQueue.main.async {
                    comp?.handleTransportDisconnect()
                }
            }

            self.shmRegion = shm
            self.gpuHost = gpu
            self.controlServer = ctrl
            self.compositor = comp

            ctrl.start()
            fputs("[host] virland-host ready (single-process Vulkan/Metal GPU Host + Rootless Wayland Compositor)\n", stderr)
        } catch {
            fputs("[host] ERROR initializing virland-host: \(error.localizedDescription)\n", stderr)
            NSApp.terminate(nil)
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        controlServer?.stop()
        if let eng = vkEngine {
            vgpu_vk_engine_destroy(eng)
            vkEngine = nil
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return false
    }
}

// MARK: - Entry Point

signal(SIGPIPE, SIG_IGN)

var shmPath = "/tmp/vgpu_shm.bin"
var shmSizeMB = 256
var endpoint: ControlEndpoint = .connectUnix("/tmp/vgpu_ctrl.sock")
var vkIcdPath: String? = nil
var virglExportPath: String? = nil
var verbose = false

let args = CommandLine.arguments
var idx = 1
while idx < args.count {
    let a = args[idx]
    switch a {
    case "--shm":
        idx += 1
        guard idx < args.count else { printUsage(); exit(1) }
        shmPath = args[idx]
    case "--shm-size-mb":
        idx += 1
        guard idx < args.count, let mb = Int(args[idx]), mb >= 16 else { printUsage(); exit(1) }
        shmSizeMB = mb
    case "--connect-unix":
        idx += 1
        guard idx < args.count else { printUsage(); exit(1) }
        endpoint = .connectUnix(args[idx])
    case "--listen-unix":
        idx += 1
        guard idx < args.count else { printUsage(); exit(1) }
        endpoint = .listenUnix(args[idx])
    case "--listen-tcp":
        idx += 1
        guard idx < args.count, let port = UInt16(args[idx]) else { printUsage(); exit(1) }
        endpoint = .listenTcp(port)
    case "--vk-icd":
        idx += 1
        guard idx < args.count else { printUsage(); exit(1) }
        vkIcdPath = args[idx]
    case "--virgl-export":
        idx += 1
        guard idx < args.count else { printUsage(); exit(1) }
        virglExportPath = args[idx]
    case "-v", "--verbose":
        verbose = true
    default:
        printUsage()
        exit(1)
    }
    idx += 1
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)

let delegate = AppDelegate(
    shmPath: shmPath,
    shmSizeBytes: shmSizeMB * 1024 * 1024,
    endpoint: endpoint,
    vkIcdPath: vkIcdPath,
    virglExportPath: virglExportPath,
    verbose: verbose
)
app.delegate = delegate
app.run()
