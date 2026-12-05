import AppKit
import Foundation
import Metal
import CVgpuProtocol

private func printUsage() {
    fputs("""
    Usage: VgpuHost [options]
    Options:
      --shm <path>           Path to ivshmem-plain backing file (default: /tmp/vgpu_shm.bin)
      --shm-size-mb <N>      Size of ivshmem file in MiB (default: 256)
      --connect-unix <path>  Connect to QEMU chardev Unix socket (default: /tmp/vgpu_ctrl.sock)
      --listen-unix <path>   Listen as Unix socket server at <path>
      --listen-tcp <port>    Listen as TCP server on 0.0.0.0:<port>
      -v, --verbose          Enable verbose protocol logging
    \n
    """, stderr)
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    private let shmPath: String
    private let shmSizeBytes: Int
    private let endpoint: ControlEndpoint
    private let verbose: Bool

    private var shmRegion: ShmRegion?
    private var gpuHost: GpuHost?
    private var controlServer: ControlServer?
    private var compositor: WaylandCompositor?

    init(shmPath: String, shmSizeBytes: Int, endpoint: ControlEndpoint, verbose: Bool) {
        self.shmPath = shmPath
        self.shmSizeBytes = shmSizeBytes
        self.endpoint = endpoint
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

            ctrl.onMessage = { [weak gpu, weak comp, weak ctrl] hdr, payload in
                guard let gpu = gpu, let comp = comp, let ctrl = ctrl else { return }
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
                    // Drain synchronously on GPU ring queue BEFORE subsequent Wayland commits run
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
            fputs("[host] VgpuHost ready (single-process GPU Host + Rootless Wayland Compositor)\n", stderr)
        } catch {
            fputs("[host] ERROR initializing VgpuHost: \(error.localizedDescription)\n", stderr)
            NSApp.terminate(nil)
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        controlServer?.stop()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        // Keep running headless when no guest windows are open
        return false
    }
}

// MARK: - Entry Point

signal(SIGPIPE, SIG_IGN)

var shmPath = "/tmp/vgpu_shm.bin"
var shmSizeMB = 256
var endpoint: ControlEndpoint = .connectUnix("/tmp/vgpu_ctrl.sock")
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
    verbose: verbose
)
app.delegate = delegate
app.run()
