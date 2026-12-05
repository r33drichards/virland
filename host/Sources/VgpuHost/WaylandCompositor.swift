import AppKit
import Foundation
import Metal
import CVgpuProtocol

/// Rootless Wayland Compositor speaking the standard Wayland wire protocol over
/// ControlServer and presenting surfaces directly via GpuHost (Metal).
///
/// Supports both simple SHM/DMA-BUF clients and modern GTK4 / libadwaita apps
/// (wl_data_device_manager, wl_subcompositor, xdg_wm_base v5, xdg_popup +
/// xdg_positioner, borderless CSD move/resize/alpha, wp_cursor_shape_v1).
final class WaylandCompositor: CompositorWindowDelegate {
    private let gpuHost: GpuHost
    private let control: ControlServer
    var verbose = false
    /// Set when QEMU's virgl IOSurface export is available: GL clients then
    /// get linux-dmabuf v4 feedback naming the guest's virtio-gpu node (the
    /// proxy fills in the device), so Mesa renders with virgl.
    var virglExport: VirglExport?

    /// vgpu_oob_dmabuf_host_ref.flags: VGPU_DMABUF_REF_VIRGL (protocol.h)
    private static let dmabufRefVirgl: UInt32 = 1 << 31
    private static let dmabufFormats: [UInt32] = [
        VGPU_FORMAT_XRGB8888,
        VGPU_FORMAT_ARGB8888,
        VGPU_FORMAT_XBGR8888,
        VGPU_FORMAT_ABGR8888,
    ]
    /// VGPU_PRESENT_ON_MAIN=1: present virgl frames on the main thread (A/B tests)
    private static let presentOnMain = ProcessInfo.processInfo.environment["VGPU_PRESENT_ON_MAIN"] != nil
    private static let modLinear: UInt64 = 0
    private static let modInvalid: UInt64 = 0x00FF_FFFF_FFFF_FFFF

    private var serialCounter: UInt32 = 1
    private var clients: [UInt32: ClientContext] = [:]

    private let bootTime = ProcessInfo.processInfo.systemUptime

    init(gpuHost: GpuHost, control: ControlServer) {
        self.gpuHost = gpuHost
        self.control = control
    }

    private func nextSerial() -> UInt32 {
        serialCounter &+= 1
        if serialCounter == 0 { serialCounter = 1 }
        return serialCounter
    }

    private func timestampMs() -> UInt32 {
        UInt32((ProcessInfo.processInfo.systemUptime - bootTime) * 1000.0)
    }

    // MARK: - Client & Object Model

    enum WlObject {
        case display
        case registry
        case compositor
        case subcompositor
        case subsurface
        case region
        case surface(SurfaceObj)
        case shm
        case shmPool(ShmPoolObj)
        case buffer(BufferObj)
        case xdgWmBase
        case xdgPositioner(XdgPositionerObj)
        case xdgSurface(XdgSurfaceObj)
        case xdgToplevel(XdgToplevelObj)
        case xdgPopup(XdgPopupObj)
        case linuxDmabuf
        case dmabufParams(DmabufParamsObj)
        case dmabufFeedback
        case seat
        case pointer
        case keyboard
        case output
        case dataDeviceManager
        case dataDevice
        case dataSource
        case dataOffer
        case cursorShapeManager
        case cursorShapeDevice
    }

    final class ShmPoolObj {
        var shmOffset: UInt64
        var size: Int
        init(shmOffset: UInt64, size: Int) {
            self.shmOffset = shmOffset
            self.size = size
        }
    }

    enum BufferBacking {
        case shm(pool: ShmPoolObj, offset: Int, width: Int, height: Int, stride: Int, format: UInt32)
        case dmabuf(hostResourceId: UInt64, width: Int, height: Int, format: UInt32, stride: Int)
        /// virtio-gpu resource rendered by Mesa virgl; copied out of QEMU on commit
        case virgl(resId: UInt32, width: Int, height: Int, format: UInt32)
    }

    final class BufferObj {
        let id: UInt32
        let backing: BufferBacking
        var destroyed = false
        init(id: UInt32, backing: BufferBacking) {
            self.id = id
            self.backing = backing
        }
    }

    final class DmabufParamsObj {
        var hostResourceId: UInt64 = 0
        var offset: UInt32 = 0
        var stride: UInt32 = 0
        var hasPlane = false
        var virgl = false
    }

    final class XdgPositionerObj {
        var width: Int32 = 200
        var height: Int32 = 200
        var anchorX: Int32 = 0
        var anchorY: Int32 = 0
        var anchorW: Int32 = 0
        var anchorH: Int32 = 0
        var anchor: UInt32 = 0
        var gravity: UInt32 = 0
        var offsetX: Int32 = 0
        var offsetY: Int32 = 0

        func computeGeometry() -> (x: Int32, y: Int32, w: Int32, h: Int32) {
            // Anchor point on parent anchor rect
            var ax = anchorX + anchorW / 2
            var ay = anchorY + anchorH / 2
            switch anchor {
            case 1: ay = anchorY                                   // top
            case 2: ay = anchorY + anchorH                         // bottom
            case 3: ax = anchorX                                   // left
            case 4: ax = anchorX + anchorW                         // right
            case 5: ax = anchorX; ay = anchorY                     // top_left
            case 6: ax = anchorX; ay = anchorY + anchorH           // bottom_left
            case 7: ax = anchorX + anchorW; ay = anchorY           // top_right
            case 8: ax = anchorX + anchorW; ay = anchorY + anchorH // bottom_right
            default: break
            }

            // Popup position relative to anchor point according to gravity
            var px = ax - width / 2
            var py = ay - height / 2
            switch gravity {
            case 1: py = ay - height                               // top
            case 2: py = ay                                        // bottom
            case 3: px = ax - width                                // left
            case 4: px = ax                                        // right
            case 5: px = ax - width; py = ay - height              // top_left
            case 6: px = ax - width; py = ay                       // bottom_left
            case 7: px = ax; py = ay - height                      // top_right
            case 8: px = ax; py = ay                               // bottom_right
            default: break
            }

            return (px + offsetX, py + offsetY, max(16, width), max(16, height))
        }
    }

    final class SurfaceObj {
        let id: UInt32
        var pendingBuffer: BufferObj?
        var hasPendingAttach = false
        var hasPendingDamage = false
        var currentBuffer: BufferObj?
        var pendingFrameCallbacks: [UInt32] = []
        var bufferScale: Int = 1

        weak var xdgSurface: XdgSurfaceObj?
        weak var toplevel: XdgToplevelObj?
        weak var popup: XdgPopupObj?
        var window: CompositorWindow?

        init(id: UInt32) {
            self.id = id
        }
    }

    final class XdgSurfaceObj {
        let id: UInt32
        weak var wlSurface: SurfaceObj?
        weak var toplevel: XdgToplevelObj?
        weak var popup: XdgPopupObj?
        var initialConfigureSent = false

        var hasWindowGeometry = false
        var geomX: Int = 0
        var geomY: Int = 0
        var geomW: Int = 0
        var geomH: Int = 0

        init(id: UInt32, wlSurface: SurfaceObj) {
            self.id = id
            self.wlSurface = wlSurface
        }
    }

    final class XdgToplevelObj {
        let id: UInt32
        weak var xdgSurface: XdgSurfaceObj?
        var title: String = "Linux Wayland Window"
        var appId: String = ""
        init(id: UInt32, xdgSurface: XdgSurfaceObj) {
            self.id = id
            self.xdgSurface = xdgSurface
        }
    }

    final class XdgPopupObj {
        let id: UInt32
        weak var xdgSurface: XdgSurfaceObj?
        weak var parentXdgSurface: XdgSurfaceObj?
        var relX: Int32 = 0
        var relY: Int32 = 0
        var width: Int32 = 200
        var height: Int32 = 200
        init(id: UInt32, xdgSurface: XdgSurfaceObj, parent: XdgSurfaceObj?) {
            self.id = id
            self.xdgSurface = xdgSurface
            self.parentXdgSurface = parent
        }
    }

    final class ClientContext {
        let id: UInt32
        var objects: [UInt32: WlObject] = [1: .display]
        var nextServerId: UInt32 = 0xFF000001
        var rxBuffer = Data()
        var oobQueue: [HostOob] = []
        var pointerId: UInt32?
        var keyboardId: UInt32?
        var seatVersion: UInt32 = 1
        var xdgWmBaseVersion: UInt32 = 1
        var focusedSurfaceId: UInt32?
        var activePopups: [UInt32] = []

        init(id: UInt32) {
            self.id = id
        }

        func allocServerId() -> UInt32 {
            let id = nextServerId
            nextServerId &+= 1
            return id
        }
    }

    // MARK: - Control Stream Entry Points (called on Main Thread)

    func handleClientConnect(clientId: UInt32) {
        if let existing = clients.removeValue(forKey: clientId) {
            cleanupClient(existing)
        }
        clients[clientId] = ClientContext(id: clientId)
        fputs("[wl] client #\(clientId) connected\n", stderr)
    }

    func handleClientDisconnect(clientId: UInt32) {
        if let ctx = clients.removeValue(forKey: clientId) {
            cleanupClient(ctx)
            fputs("[wl] client #\(clientId) disconnected\n", stderr)
        }
    }

    func handleTransportDisconnect() {
        for (_, ctx) in clients {
            cleanupClient(ctx)
        }
        clients.removeAll()
    }

    private func cleanupClient(_ ctx: ClientContext) {
        for (_, obj) in ctx.objects {
            if case .surface(let surf) = obj {
                surf.window?.destroyWindow()
                surf.window = nil
            }
        }
        ctx.objects.removeAll()
    }

    func handleWaylandWire(clientId: UInt32, payload: Data) {
        guard let decoded = WaylandWireCodec.decodePacket(payload) else { return }
        let ctx: ClientContext
        if let existing = clients[clientId] {
            ctx = existing
        } else {
            ctx = ClientContext(id: clientId)
            clients[clientId] = ctx
        }

        ctx.oobQueue.append(contentsOf: decoded.oobs)
        ctx.rxBuffer.append(decoded.wire)

        var off = 0
        while ctx.rxBuffer.count - off >= 8 {
            let objId = ctx.rxBuffer.withUnsafeBytes {
                UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: off, as: UInt32.self))
            }
            let sizeOp = ctx.rxBuffer.withUnsafeBytes {
                UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: off + 4, as: UInt32.self))
            }
            let opcode = UInt16(sizeOp & 0xFFFF)
            let msgSize = Int(sizeOp >> 16)
            if msgSize < 8 || (msgSize & 3) != 0 {
                fputs("[wl] client #\(clientId) malformed msgSize=\(msgSize)\n", stderr)
                break
            }
            if ctx.rxBuffer.count - off < msgSize { break }

            let base = ctx.rxBuffer.startIndex
            let body = Data(ctx.rxBuffer[(base + off + 8) ..< (base + off + msgSize)])
            dispatchMessage(ctx: ctx, objectId: objId, opcode: opcode, body: body)
            off += msgSize
        }

        if off >= ctx.rxBuffer.count {
            ctx.rxBuffer.removeAll(keepingCapacity: true)
        } else if off > 0 {
            ctx.rxBuffer = Data(ctx.rxBuffer.dropFirst(off))
        }
    }

    // MARK: - Wayland Request Dispatch

    private func sendEvents(_ clientId: UInt32, wire: Data, inlineBlobs: [Data] = []) {
        guard !wire.isEmpty else { return }
        let pkt = WaylandWireCodec.encodePacket(wire: wire, inlineBlobs: inlineBlobs)
        control.sendFrame(type: VGPU_MSG_WAYLAND_WIRE, clientId: clientId, payload: pkt)
    }

    private func sendDeleteId(_ ctx: ClientContext, id: UInt32) {
        guard id < 0xFF000000 else { return }
        let msg = WlWriter.encodeMessage(objectId: 1, opcode: 1) { w in
            w.appendU32(id)
        }
        sendEvents(ctx.id, wire: msg)
    }

    private func dispatchMessage(ctx: ClientContext, objectId: UInt32, opcode: UInt16, body: Data) {
        guard let obj = ctx.objects[objectId] else {
            if verbose {
                fputs("[wl] client #\(ctx.id) msg for unknown object \(objectId) op=\(opcode)\n", stderr)
            }
            return
        }
        var r = WlReader(data: body)

        switch obj {
        case .display:
            handleDisplay(ctx: ctx, opcode: opcode, r: &r)
        case .registry:
            handleRegistry(ctx: ctx, opcode: opcode, r: &r)
        case .compositor:
            handleCompositor(ctx: ctx, opcode: opcode, r: &r)
        case .subcompositor:
            handleSubcompositor(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        case .subsurface:
            if opcode == 0 { // destroy
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .region:
            if opcode == 0 { // destroy
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .shm:
            handleShm(ctx: ctx, opcode: opcode, r: &r)
        case .shmPool(let pool):
            handleShmPool(ctx: ctx, poolId: objectId, pool: pool, opcode: opcode, r: &r)
        case .buffer(let buf):
            if opcode == 0 { // destroy
                buf.destroyed = true
                if case .virgl(let resId, _, _, _) = buf.backing {
                    virglExport?.release(resId: resId)
                }
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .surface(let surf):
            handleSurface(ctx: ctx, surf: surf, opcode: opcode, r: &r)
        case .xdgWmBase:
            handleXdgWmBase(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        case .xdgPositioner(let pos):
            handleXdgPositioner(ctx: ctx, posId: objectId, pos: pos, opcode: opcode, r: &r)
        case .xdgSurface(let xsurf):
            handleXdgSurface(ctx: ctx, xsurf: xsurf, opcode: opcode, r: &r)
        case .xdgToplevel(let top):
            handleXdgToplevel(ctx: ctx, top: top, opcode: opcode, r: &r)
        case .xdgPopup(let pop):
            handleXdgPopup(ctx: ctx, pop: pop, opcode: opcode, r: &r)
        case .linuxDmabuf:
            handleLinuxDmabuf(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        case .dmabufParams(let params):
            handleDmabufParams(ctx: ctx, paramsId: objectId, params: params, opcode: opcode, r: &r)
        case .dmabufFeedback:
            if opcode == 0 { // destroy
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .seat:
            handleSeat(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        case .pointer:
            if opcode == 1 { // release
                if ctx.pointerId == objectId { ctx.pointerId = nil }
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .keyboard:
            if opcode == 0 { // release
                if ctx.keyboardId == objectId { ctx.keyboardId = nil }
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .output:
            if opcode == 0 { // release
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .dataDeviceManager:
            handleDataDeviceManager(ctx: ctx, opcode: opcode, r: &r)
        case .dataDevice:
            if opcode == 2 { // release
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .dataSource:
            if opcode == 1 { // destroy
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .dataOffer:
            if opcode == 2 { // destroy
                ctx.objects.removeValue(forKey: objectId)
                sendDeleteId(ctx, id: objectId)
            }
        case .cursorShapeManager:
            handleCursorShapeManager(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        case .cursorShapeDevice:
            handleCursorShapeDevice(ctx: ctx, objId: objectId, opcode: opcode, r: &r)
        }
    }

    private func handleDisplay(ctx: ClientContext, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // sync(new_id callback)
            guard let cbId = r.readU32() else { return }
            var out = Data()
            out.append(WlWriter.encodeMessage(objectId: cbId, opcode: 0) { w in
                w.appendU32(nextSerial())
            })
            out.append(WlWriter.encodeMessage(objectId: 1, opcode: 1) { w in
                w.appendU32(cbId)
            })
            sendEvents(ctx.id, wire: out)

        case 1: // get_registry(new_id registry)
            guard let regId = r.readU32() else { return }
            ctx.objects[regId] = .registry
            let globals: [(UInt32, String, UInt32)] = [
                (1, "wl_compositor", 5),
                (2, "wl_shm", 1),
                (3, "xdg_wm_base", 5),
                (4, "zwp_linux_dmabuf_v1", virglExport != nil ? 4 : 3),
                (5, "wl_seat", 7),
                (6, "wl_output", 4),
                (7, "wl_subcompositor", 1),
                (8, "wl_data_device_manager", 3),
                (9, "wp_cursor_shape_manager_v1", 1),
            ]
            var out = Data()
            for (name, iface, ver) in globals {
                out.append(WlWriter.encodeMessage(objectId: regId, opcode: 0) { w in
                    w.appendU32(name)
                    w.appendString(iface)
                    w.appendU32(ver)
                })
            }
            sendEvents(ctx.id, wire: out)

        default:
            break
        }
    }

    private func handleRegistry(ctx: ClientContext, opcode: UInt16, r: inout WlReader) {
        guard opcode == 0,
              let _ = r.readU32(),
              let iface = r.readString(),
              let ver = r.readU32(),
              let newId = r.readU32() else { return }

        if verbose {
            fputs("[wl] client #\(ctx.id) bind \(iface) v\(ver) -> \(newId)\n", stderr)
        }

        switch iface {
        case "wl_compositor":
            ctx.objects[newId] = .compositor

        case "wl_subcompositor":
            ctx.objects[newId] = .subcompositor

        case "wl_data_device_manager":
            ctx.objects[newId] = .dataDeviceManager

        case "wp_cursor_shape_manager_v1":
            ctx.objects[newId] = .cursorShapeManager

        case "wl_shm":
            ctx.objects[newId] = .shm
            var out = Data()
            for fmt: UInt32 in [0, 1] {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 0) { w in
                    w.appendU32(fmt)
                })
            }
            sendEvents(ctx.id, wire: out)

        case "xdg_wm_base":
            ctx.objects[newId] = .xdgWmBase
            ctx.xdgWmBaseVersion = ver

        case "zwp_linux_dmabuf_v1":
            ctx.objects[newId] = .linuxDmabuf
            // v4 clients get formats from feedback objects instead
            guard ver < 4 else { break }
            var out = Data()
            for fmt in Self.dmabufFormats {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 0) { w in
                    w.appendU32(fmt)
                })
                if ver >= 3 {
                    out.append(WlWriter.encodeMessage(objectId: newId, opcode: 1) { w in
                        w.appendU32(fmt); w.appendU32(0); w.appendU32(0)
                    })
                    out.append(WlWriter.encodeMessage(objectId: newId, opcode: 1) { w in
                        w.appendU32(fmt); w.appendU32(0x00FFFFFF); w.appendU32(0xFFFFFFFF)
                    })
                }
            }
            sendEvents(ctx.id, wire: out)

        case "wl_seat":
            ctx.objects[newId] = .seat
            ctx.seatVersion = ver
            var out = Data()
            out.append(WlWriter.encodeMessage(objectId: newId, opcode: 0) { w in
                w.appendU32(3) // POINTER | KEYBOARD
            })
            if ver >= 2 {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 1) { w in
                    w.appendString("vgpu-seat")
                })
            }
            sendEvents(ctx.id, wire: out)

        case "wl_output":
            ctx.objects[newId] = .output
            let screen = NSScreen.main
            let scale = Int32(screen?.backingScaleFactor ?? 2.0)
            let wPx = Int32((screen?.frame.width ?? 1440) * CGFloat(scale))
            let hPx = Int32((screen?.frame.height ?? 900) * CGFloat(scale))
            var out = Data()
            out.append(WlWriter.encodeMessage(objectId: newId, opcode: 0) { w in
                w.appendI32(0); w.appendI32(0)
                w.appendI32(340); w.appendI32(220)
                w.appendI32(0)
                w.appendString("Apple")
                w.appendString("VgpuHost Display")
                w.appendI32(0)
            })
            out.append(WlWriter.encodeMessage(objectId: newId, opcode: 1) { w in
                w.appendU32(3)
                w.appendI32(wPx)
                w.appendI32(hPx)
                w.appendI32(60000)
            })
            if ver >= 2 {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 3) { w in
                    w.appendI32(scale)
                })
            }
            if ver >= 4 {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 4) { w in
                    w.appendString("VGPU-1")
                })
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 5) { w in
                    w.appendString("Apple Silicon VgpuHost Display")
                })
            }
            if ver >= 2 {
                out.append(WlWriter.encodeMessage(objectId: newId, opcode: 2)) // done
            }
            sendEvents(ctx.id, wire: out)

        default:
            break
        }
    }

    private func handleCompositor(ctx: ClientContext, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // create_surface(new_id)
            guard let sid = r.readU32() else { return }
            ctx.objects[sid] = .surface(SurfaceObj(id: sid))
        case 1: // create_region(new_id)
            guard let rid = r.readU32() else { return }
            ctx.objects[rid] = .region
        default:
            break
        }
    }

    private func handleSubcompositor(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        case 1: // get_subsurface(new_id id, object surface, object parent)
            guard let subId = r.readU32() else { return }
            ctx.objects[subId] = .subsurface
        default:
            break
        }
    }

    private func handleDataDeviceManager(ctx: ClientContext, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // create_data_source(new_id)
            guard let id = r.readU32() else { return }
            ctx.objects[id] = .dataSource
        case 1: // get_data_device(new_id, object seat)
            guard let id = r.readU32() else { return }
            ctx.objects[id] = .dataDevice
        default:
            break
        }
    }

    private func handleCursorShapeManager(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        case 1, 2: // get_pointer / get_tablet_tool_v2
            guard let devId = r.readU32() else { return }
            ctx.objects[devId] = .cursorShapeDevice
        default:
            break
        }
    }

    private func handleCursorShapeDevice(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        case 1: // set_shape(uint32 serial, uint32 shape)
            guard let _ = r.readU32(), let shape = r.readU32() else { return }
            KeyMap.nsCursor(forWaylandShape: shape).set()
        default:
            break
        }
    }

    private func handleShm(ctx: ClientContext, opcode: UInt16, r: inout WlReader) {
        guard opcode == 0,
              let poolId = r.readU32(),
              let size = r.readI32() else { return }

        guard !ctx.oobQueue.isEmpty,
              case .shmDirect(let ref) = ctx.oobQueue.removeFirst() else {
            fputs("[wl] wl_shm.create_pool missing OOB_SHM_DIRECT_REF\n", stderr)
            return
        }

        let pool = ShmPoolObj(shmOffset: ref.shm_offset, size: max(Int(size), Int(ref.size)))
        ctx.objects[poolId] = .shmPool(pool)
        if verbose {
            fputs("[wl] client #\(ctx.id) shm_pool \(poolId) @ ivshmem 0x\(String(ref.shm_offset, radix: 16)) size=\(pool.size)\n", stderr)
        }
    }

    private func handleShmPool(ctx: ClientContext, poolId: UInt32, pool: ShmPoolObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // create_buffer(new_id, offset, width, height, stride, format)
            guard let bufId = r.readU32(),
                  let offset = r.readI32(),
                  let width = r.readI32(),
                  let height = r.readI32(),
                  let stride = r.readI32(),
                  let format = r.readU32() else { return }
            let buf = BufferObj(id: bufId, backing: .shm(
                pool: pool,
                offset: Int(offset),
                width: Int(width),
                height: Int(height),
                stride: Int(stride),
                format: format
            ))
            ctx.objects[bufId] = .buffer(buf)

        case 1: // destroy
            ctx.objects.removeValue(forKey: poolId)
            sendDeleteId(ctx, id: poolId)

        case 2: // resize(int32 new_size)
            guard let newSize = r.readI32() else { return }
            pool.size = Int(newSize)
            if let first = ctx.oobQueue.first, case .shmDirect(let ref) = first {
                ctx.oobQueue.removeFirst()
                pool.shmOffset = ref.shm_offset
                pool.size = max(Int(newSize), Int(ref.size))
            }

        default:
            break
        }
    }

    private func handleLinuxDmabuf(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        case 1: // create_params(new_id)
            guard let pid = r.readU32() else { return }
            ctx.objects[pid] = .dmabufParams(DmabufParamsObj())
        case 2, 3: // get_default_feedback(new_id) / get_surface_feedback(new_id, surface)
            guard let fid = r.readU32() else { return }
            ctx.objects[fid] = .dmabufFeedback
            sendDmabufFeedback(ctx: ctx, feedbackId: fid)
        default:
            break
        }
    }

    /// One tranche: every format, LINEAR or implicit modifier, on the main
    /// device. The device id is a placeholder the guest proxy replaces with
    /// its virtio-gpu render node (dev_t), which makes Mesa pick virgl.
    private func sendDmabufFeedback(ctx: ClientContext, feedbackId fid: UInt32) {
        var table = [UInt8]()
        var indices = [UInt8]()
        for fmt in Self.dmabufFormats {
            for modifier in [Self.modLinear, Self.modInvalid] {
                let idx = UInt16(table.count / 16)
                withUnsafeBytes(of: fmt.littleEndian) { table.append(contentsOf: $0) }
                table.append(contentsOf: [0, 0, 0, 0])
                withUnsafeBytes(of: modifier.littleEndian) { table.append(contentsOf: $0) }
                withUnsafeBytes(of: idx.littleEndian) { indices.append(contentsOf: $0) }
            }
        }
        let placeholderDev = [UInt8](repeating: 0, count: 8)

        var out = Data()
        // format_table(fd, size): the fd travels as an inline blob
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 1) { w in
            w.appendU32(UInt32(table.count))
        })
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 2) { w in // main_device
            w.appendArrayBytes(placeholderDev)
        })
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 4) { w in // tranche_target_device
            w.appendArrayBytes(placeholderDev)
        })
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 5) { w in // tranche_formats
            w.appendArrayBytes(indices)
        })
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 6) { w in // tranche_flags
            w.appendU32(0)
        })
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 3)) // tranche_done
        out.append(WlWriter.encodeMessage(objectId: fid, opcode: 0)) // done
        sendEvents(ctx.id, wire: out, inlineBlobs: [Data(table)])
    }

    private func handleDmabufParams(ctx: ClientContext, paramsId: UInt32, params: DmabufParamsObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: paramsId)
            sendDeleteId(ctx, id: paramsId)

        case 1: // add(plane_idx, offset, stride, mod_hi, mod_lo) + OOB_DMABUF_HOST_REF
            guard let _ = r.readU32(),
                  let offset = r.readU32(),
                  let stride = r.readU32(),
                  let _ = r.readU32(),
                  let _ = r.readU32() else { return }

            guard !ctx.oobQueue.isEmpty,
                  case .dmabufHost(let ref) = ctx.oobQueue.removeFirst() else {
                fputs("[wl] dmabuf_params.add missing OOB_DMABUF_HOST_REF\n", stderr)
                return
            }
            params.hostResourceId = ref.host_resource_id
            params.virgl = (ref.flags & Self.dmabufRefVirgl) != 0
            params.offset = offset
            params.stride = stride > 0 ? stride : ref.stride
            params.hasPlane = ref.host_resource_id != 0
            if params.virgl && virglExport == nil {
                // a virtio-gpu buffer, but nothing can copy it out of QEMU:
                // fail the buffer so the client can fall back
                fputs("[wl] client #\(ctx.id) virgl dma-buf without --virgl-export; rejecting\n", stderr)
                params.hasPlane = false
            }

        case 2: // create(width, height, format, flags)
            guard let width = r.readI32(),
                  let height = r.readI32(),
                  let format = r.readU32(),
                  let _ = r.readU32() else { return }
            if !params.hasPlane || params.hostResourceId == 0 {
                let msg = WlWriter.encodeMessage(objectId: paramsId, opcode: 1) // failed
                sendEvents(ctx.id, wire: msg)
                return
            }
            let bufId = ctx.allocServerId()
            let buf = BufferObj(id: bufId, backing: dmabufBacking(params, width, height, format))
            ctx.objects[bufId] = .buffer(buf)
            let msg = WlWriter.encodeMessage(objectId: paramsId, opcode: 0) { w in
                w.appendU32(bufId)
            }
            sendEvents(ctx.id, wire: msg)

        case 3: // create_immed(new_id buffer, width, height, format, flags)
            guard let bufId = r.readU32(),
                  let width = r.readI32(),
                  let height = r.readI32(),
                  let format = r.readU32(),
                  let _ = r.readU32() else { return }
            let buf = BufferObj(id: bufId, backing: dmabufBacking(params, width, height, format))
            ctx.objects[bufId] = .buffer(buf)
            if !params.hasPlane || params.hostResourceId == 0 {
                // the buffer exists (so its destroy is valid) but is unusable
                sendEvents(ctx.id, wire: WlWriter.encodeMessage(objectId: paramsId, opcode: 1)) // failed
            }

        default:
            break
        }
    }

    private func dmabufBacking(_ params: DmabufParamsObj, _ width: Int32, _ height: Int32,
                               _ format: UInt32) -> BufferBacking {
        if params.virgl {
            return .virgl(resId: UInt32(truncatingIfNeeded: params.hostResourceId),
                          width: Int(width), height: Int(height), format: format)
        }
        return .dmabuf(hostResourceId: params.hostResourceId, width: Int(width),
                       height: Int(height), format: format, stride: Int(params.stride))
    }

    private func handleXdgWmBase(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        case 1: // create_positioner(new_id)
            guard let pid = r.readU32() else { return }
            ctx.objects[pid] = .xdgPositioner(XdgPositionerObj())
        case 2: // get_xdg_surface(new_id, object wl_surface)
            guard let xid = r.readU32(),
                  let sid = r.readU32(),
                  case .surface(let surf) = ctx.objects[sid] else { return }
            let xsurf = XdgSurfaceObj(id: xid, wlSurface: surf)
            surf.xdgSurface = xsurf
            ctx.objects[xid] = .xdgSurface(xsurf)
        case 3: // pong(serial)
            _ = r.readU32()
        default:
            break
        }
    }

    private func handleXdgPositioner(ctx: ClientContext, posId: UInt32, pos: XdgPositionerObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            ctx.objects.removeValue(forKey: posId)
            sendDeleteId(ctx, id: posId)
        case 1: // set_size(w, h)
            if let w = r.readI32(), let h = r.readI32() { pos.width = w; pos.height = h }
        case 2: // set_anchor_rect(x, y, w, h)
            if let x = r.readI32(), let y = r.readI32(), let w = r.readI32(), let h = r.readI32() {
                pos.anchorX = x; pos.anchorY = y; pos.anchorW = w; pos.anchorH = h
            }
        case 3: // set_anchor(anchor)
            if let a = r.readU32() { pos.anchor = a }
        case 4: // set_gravity(gravity)
            if let g = r.readU32() { pos.gravity = g }
        case 6: // set_offset(x, y)
            if let ox = r.readI32(), let oy = r.readI32() { pos.offsetX = ox; pos.offsetY = oy }
        default:
            break
        }
    }

    private func handleXdgSurface(ctx: ClientContext, xsurf: XdgSurfaceObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            xsurf.wlSurface?.window?.destroyWindow()
            xsurf.wlSurface?.window = nil
            ctx.objects.removeValue(forKey: xsurf.id)
            sendDeleteId(ctx, id: xsurf.id)
        case 1: // get_toplevel(new_id)
            guard let tid = r.readU32() else { return }
            let top = XdgToplevelObj(id: tid, xdgSurface: xsurf)
            xsurf.toplevel = top
            xsurf.wlSurface?.toplevel = top
            ctx.objects[tid] = .xdgToplevel(top)
        case 2: // get_popup(new_id, object parent_xdg_surface, object positioner)
            guard let popId = r.readU32(),
                  let parentId = r.readU32(),
                  let posId = r.readU32() else { return }
            var parentXsurf: XdgSurfaceObj? = nil
            if parentId != 0, case .xdgSurface(let px) = ctx.objects[parentId] {
                parentXsurf = px
            }
            let pop = XdgPopupObj(id: popId, xdgSurface: xsurf, parent: parentXsurf)
            if case .xdgPositioner(let pos) = ctx.objects[posId] {
                let g = pos.computeGeometry()
                pop.relX = g.x; pop.relY = g.y; pop.width = g.w; pop.height = g.h
            }
            xsurf.popup = pop
            xsurf.wlSurface?.popup = pop
            ctx.objects[popId] = .xdgPopup(pop)
            ctx.activePopups.append(popId)
        case 3: // set_window_geometry(x, y, w, h)
            guard let gx = r.readI32(), let gy = r.readI32(),
                  let gw = r.readI32(), let gh = r.readI32() else { return }
            xsurf.hasWindowGeometry = true
            xsurf.geomX = Int(gx)
            xsurf.geomY = Int(gy)
            xsurf.geomW = Int(gw)
            xsurf.geomH = Int(gh)
        case 4: // ack_configure(serial)
            _ = r.readU32()
        default:
            break
        }
    }

    private func handleXdgToplevel(ctx: ClientContext, top: XdgToplevelObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            top.xdgSurface?.wlSurface?.window?.destroyWindow()
            top.xdgSurface?.wlSurface?.window = nil
            ctx.objects.removeValue(forKey: top.id)
            sendDeleteId(ctx, id: top.id)
        case 2: // set_title(string)
            guard let title = r.readString() else { return }
            top.title = title
            top.xdgSurface?.wlSurface?.window?.setTitle(title)
        case 3: // set_app_id(string)
            if let appId = r.readString() { top.appId = appId }
        case 5: // move(seat, serial)
            top.xdgSurface?.wlSurface?.window?.beginInteractiveMove()
        case 6: // resize(seat, serial, edges)
            guard let _ = r.readU32(), let _ = r.readU32(), let edges = r.readU32() else { return }
            top.xdgSurface?.wlSurface?.window?.beginInteractiveResize(edges: edges)
        case 9: // set_maximized
            top.xdgSurface?.wlSurface?.window?.setMaximized(true)
        case 10: // unset_maximized
            top.xdgSurface?.wlSurface?.window?.setMaximized(false)
        case 13: // set_minimized
            top.xdgSurface?.wlSurface?.window?.setMinimized()
        default:
            break
        }
    }

    private func handleXdgPopup(ctx: ClientContext, pop: XdgPopupObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            pop.xdgSurface?.wlSurface?.window?.destroyWindow()
            pop.xdgSurface?.wlSurface?.window = nil
            ctx.activePopups.removeAll { $0 == pop.id }
            ctx.objects.removeValue(forKey: pop.id)
            sendDeleteId(ctx, id: pop.id)
        case 1: // grab(seat, serial)
            break
        case 2: // reposition(positioner, token)
            guard let posId = r.readU32(), let token = r.readU32() else { return }
            if case .xdgPositioner(let pos) = ctx.objects[posId] {
                let g = pos.computeGeometry()
                pop.relX = g.x; pop.relY = g.y; pop.width = g.w; pop.height = g.h
            }
            var out = Data()
            // xdg_popup.repositioned (opcode 2)
            out.append(WlWriter.encodeMessage(objectId: pop.id, opcode: 2) { w in
                w.appendU32(token)
            })
            // xdg_popup.configure (opcode 0)
            out.append(WlWriter.encodeMessage(objectId: pop.id, opcode: 0) { w in
                w.appendI32(pop.relX); w.appendI32(pop.relY)
                w.appendI32(pop.width); w.appendI32(pop.height)
            })
            if let xsurf = pop.xdgSurface {
                out.append(WlWriter.encodeMessage(objectId: xsurf.id, opcode: 0) { w in
                    w.appendU32(nextSerial())
                })
            }
            sendEvents(ctx.id, wire: out)
        default:
            break
        }
    }

    private func dismissPopups(_ ctx: ClientContext, exceptSurfaceId: UInt32? = nil) {
        var remaining: [UInt32] = []
        var out = Data()
        for popId in ctx.activePopups {
            if case .xdgPopup(let pop) = ctx.objects[popId] {
                if let keep = exceptSurfaceId, pop.xdgSurface?.wlSurface?.id == keep {
                    remaining.append(popId)
                    continue
                }
                // xdg_popup.popup_done (opcode 1)
                out.append(WlWriter.encodeMessage(objectId: pop.id, opcode: 1))
            }
        }
        ctx.activePopups = remaining
        sendEvents(ctx.id, wire: out)
    }

    private func handleSeat(ctx: ClientContext, objId: UInt32, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // get_pointer(new_id)
            guard let pid = r.readU32() else { return }
            ctx.objects[pid] = .pointer
            ctx.pointerId = pid
        case 1: // get_keyboard(new_id)
            guard let kid = r.readU32() else { return }
            ctx.objects[kid] = .keyboard
            ctx.keyboardId = kid

            let kmData = KeyMap.xkbKeymapData
            let kmMsg = WlWriter.encodeMessage(objectId: kid, opcode: 0) { w in
                w.appendU32(1) // WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1
                w.appendU32(UInt32(kmData.count))
            }
            sendEvents(ctx.id, wire: kmMsg, inlineBlobs: [kmData])

            if ctx.seatVersion >= 4 {
                let repMsg = WlWriter.encodeMessage(objectId: kid, opcode: 5) { w in
                    w.appendI32(25)
                    w.appendI32(400)
                }
                sendEvents(ctx.id, wire: repMsg)
            }
        case 3: // release
            ctx.objects.removeValue(forKey: objId)
            sendDeleteId(ctx, id: objId)
        default:
            break
        }
    }

    private func handleSurface(ctx: ClientContext, surf: SurfaceObj, opcode: UInt16, r: inout WlReader) {
        switch opcode {
        case 0: // destroy
            surf.window?.destroyWindow()
            surf.window = nil
            ctx.objects.removeValue(forKey: surf.id)
            sendDeleteId(ctx, id: surf.id)

        case 1: // attach(object buffer, int32 x, int32 y)
            guard let bufId = r.readU32() else { return }
            _ = r.readI32()
            _ = r.readI32()
            if bufId == 0 {
                surf.pendingBuffer = nil
            } else if case .buffer(let b) = ctx.objects[bufId] {
                surf.pendingBuffer = b
            }
            surf.hasPendingAttach = true

        case 2, 9: // damage(x, y, w, h) / damage_buffer(x, y, w, h)
            surf.hasPendingDamage = true

        case 3: // frame(new_id callback)
            guard let cbId = r.readU32() else { return }
            surf.pendingFrameCallbacks.append(cbId)

        case 8: // set_buffer_scale(int32 scale)
            if let sc = r.readI32(), sc > 0 {
                surf.bufferScale = Int(sc)
            }

        case 6: // commit()
            commitSurface(ctx: ctx, surf: surf)

        default:
            break
        }
    }

    private func commitSurface(ctx: ClientContext, surf: SurfaceObj) {
        let didAttach = surf.hasPendingAttach
        let didDamage = surf.hasPendingDamage
        surf.hasPendingDamage = false
        if surf.hasPendingAttach {
            surf.currentBuffer = surf.pendingBuffer
            surf.hasPendingAttach = false
        }

        // XDG Shell initial configure handshake on first empty commit
        if let xsurf = surf.xdgSurface, !xsurf.initialConfigureSent {
            xsurf.initialConfigureSent = true
            var out = Data()
            if let top = xsurf.toplevel {
                if ctx.xdgWmBaseVersion >= 5 {
                    // xdg_toplevel.wm_capabilities (opcode 3): maximize(2), minimize(4)
                    out.append(WlWriter.encodeMessage(objectId: top.id, opcode: 3) { w in
                        w.appendArray([2, 4])
                    })
                }
                if ctx.xdgWmBaseVersion >= 4 {
                    let screen = NSScreen.main?.visibleFrame
                    let bw = Int32(screen?.width ?? 1280)
                    let bh = Int32(screen?.height ?? 800)
                    // xdg_toplevel.configure_bounds (opcode 2)
                    out.append(WlWriter.encodeMessage(objectId: top.id, opcode: 2) { w in
                        w.appendI32(bw)
                        w.appendI32(bh)
                    })
                }
                // xdg_toplevel.configure(0, 0, [ACTIVATED=4])
                out.append(WlWriter.encodeMessage(objectId: top.id, opcode: 0) { w in
                    w.appendI32(0)
                    w.appendI32(0)
                    w.appendArray([4])
                })
            } else if let pop = xsurf.popup {
                // xdg_popup.configure(x, y, w, h)
                out.append(WlWriter.encodeMessage(objectId: pop.id, opcode: 0) { w in
                    w.appendI32(pop.relX)
                    w.appendI32(pop.relY)
                    w.appendI32(pop.width)
                    w.appendI32(pop.height)
                })
            }
            out.append(WlWriter.encodeMessage(objectId: xsurf.id, opcode: 0) { w in
                w.appendU32(nextSerial())
            })
            sendEvents(ctx.id, wire: out)
        }

        let frameCallbacks = surf.pendingFrameCallbacks
        surf.pendingFrameCallbacks.removeAll()

        guard let buf = surf.currentBuffer, (didAttach || didDamage) else {
            fireFrameCallbacks(ctxId: ctx.id, callbacks: frameCallbacks)
            return
        }

        let bufW: Int
        let bufH: Int
        let hasAlpha: Bool
        switch buf.backing {
        case .shm(_, _, let w, let h, _, let fmt):
            bufW = w; bufH = h; hasAlpha = (fmt == 0)
        case .dmabuf(_, let w, let h, let fmt, _):
            bufW = w; bufH = h; hasAlpha = !GpuHost.isOpaqueFormat(fmt)
        case .virgl(_, let w, let h, let fmt):
            bufW = w; bufH = h; hasAlpha = !GpuHost.isOpaqueFormat(fmt)
        }

        let logicalW = max(1, bufW / max(1, surf.bufferScale))
        let logicalH = max(1, bufH / max(1, surf.bufferScale))

        let isCSD = (surf.xdgSurface?.hasWindowGeometry == true) &&
                    ((surf.xdgSurface?.geomX ?? 0) > 0 || (surf.xdgSurface?.geomY ?? 0) > 0)

        if surf.window == nil {
            if let top = surf.toplevel {
                let win = CompositorWindow(
                    clientId: ctx.id,
                    surfaceId: surf.id,
                    toplevelId: top.id,
                    device: gpuHost.device,
                    initialWidth: logicalW,
                    initialHeight: logicalH,
                    title: top.title,
                    borderlessCSD: isCSD
                )
                win.delegate = self
                surf.window = win
            } else if let pop = surf.popup {
                let win = CompositorWindow(
                    clientId: ctx.id,
                    surfaceId: surf.id,
                    toplevelId: pop.id,
                    device: gpuHost.device,
                    initialWidth: logicalW,
                    initialHeight: logicalH,
                    title: "",
                    borderlessCSD: true,
                    isPopup: true
                )
                win.delegate = self
                surf.window = win
            }
        }

        guard let win = surf.window else {
            // Non-windowed surface (e.g. cursor surface): release buffer & fire frame callbacks immediately
            var out = Data()
            if !buf.destroyed {
                out.append(WlWriter.encodeMessage(objectId: buf.id, opcode: 0))
            }
            sendEvents(ctx.id, wire: out)
            fireFrameCallbacks(ctxId: ctx.id, callbacks: frameCallbacks)
            return
        }

        if isCSD && !win.isBorderlessCSD {
            win.enableBorderlessCSD()
        }
        if let xsurf = surf.xdgSurface, xsurf.hasWindowGeometry, xsurf.geomW > 0, xsurf.geomH > 0 {
            win.csdMarginW = max(0, logicalW - xsurf.geomW)
            win.csdMarginH = max(0, logicalH - xsurf.geomH)
        }
        if hasAlpha || win.isBorderlessCSD {
            win.metalLayer.isOpaque = false
        }

        if let pop = surf.popup, let parentXsurf = pop.parentXdgSurface,
           let parentWin = parentXsurf.wlSurface?.window {
            let popGeomX = surf.xdgSurface?.geomX ?? 0
            let popGeomY = surf.xdgSurface?.geomY ?? 0
            win.positionPopup(
                relativeTo: parentWin,
                parentGeomX: parentXsurf.geomX,
                parentGeomY: parentXsurf.geomY,
                relX: Int(pop.relX) - popGeomX,
                relY: Int(pop.relY) - popGeomY,
                logicalW: logicalW,
                logicalH: logicalH
            )
        } else {
            win.ensureShown(logicalWidth: logicalW, logicalHeight: logicalH)
        }

        let clientId = ctx.id
        let onDone: () -> Void = { [weak self, weak buf] in
            DispatchQueue.main.async {
                guard let self = self else { return }
                var out = Data()
                if didAttach, let buf = buf, !buf.destroyed {
                    out.append(WlWriter.encodeMessage(objectId: buf.id, opcode: 0))
                }
                let ts = self.timestampMs()
                for cbId in frameCallbacks {
                    out.append(WlWriter.encodeMessage(objectId: cbId, opcode: 0) { w in
                        w.appendU32(ts)
                    })
                    out.append(WlWriter.encodeMessage(objectId: 1, opcode: 1) { w in
                        w.appendU32(cbId)
                    })
                }
                self.sendEvents(clientId, wire: out)
            }
        }

        switch buf.backing {
        case .shm(let pool, let offset, let w, let h, let stride, let fmt):
            gpuHost.presentShm(
                layer: win.metalLayer,
                shmOffset: pool.shmOffset + UInt64(offset),
                width: w,
                height: h,
                stride: stride,
                bufferScale: surf.bufferScale,
                wlShmFormat: fmt,
                stagingTexture: &win.stagingTexture,
                onCompleted: onDone
            )

        case .dmabuf(let hostResId, _, _, let fmt, _):
            gpuHost.presentDmabuf(
                layer: win.metalLayer,
                hostResourceId: hostResId,
                bufferScale: surf.bufferScale,
                drmFormat: fmt,
                onCompleted: onDone
            )

        case .virgl(let resId, _, _, let fmt):
            guard let vx = virglExport else {
                onDone()
                return
            }
            // Presented when QEMU's copy has completed; the main thread does
            // not wait for it. Replies come back in commit order.
            let bufferScale = surf.bufferScale
            vx.export(resId: resId) { [weak self, weak win] tex in
                guard let self = self, let win = win, let tex = tex else {
                    onDone()
                    return
                }
                self.gpuHost.presentTexture(
                    layer: win.metalLayer,
                    texture: tex,
                    bufferScale: bufferScale,
                    drmFormat: fmt,
                    queue: Self.presentOnMain ? nil : win.presentQueue,
                    onCompleted: onDone
                )
            }
        }
    }

    private func fireFrameCallbacks(ctxId: UInt32, callbacks: [UInt32]) {
        guard !callbacks.isEmpty else { return }
        let ts = timestampMs()
        var out = Data()
        for cbId in callbacks {
            out.append(WlWriter.encodeMessage(objectId: cbId, opcode: 0) { w in
                w.appendU32(ts)
            })
            out.append(WlWriter.encodeMessage(objectId: 1, opcode: 1) { w in
                w.appendU32(cbId)
            })
        }
        sendEvents(ctxId, wire: out)
    }

    // MARK: - CompositorWindowDelegate (macOS -> Guest Wayland Events)

    func windowDidRequestResize(_ window: CompositorWindow, width: Int32, height: Int32, liveResize: Bool) {
        guard !window.isPopup,
              let ctx = clients[window.clientId],
              case .surface(let surf) = ctx.objects[window.surfaceId],
              let xsurf = surf.xdgSurface,
              let top = surf.toplevel else { return }

        var states: [UInt32] = [4] // ACTIVATED
        if liveResize { states.append(3) } // RESIZING
        if window.isMaximized { states.append(1) } // MAXIMIZED
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: top.id, opcode: 0) { w in
            w.appendI32(width)
            w.appendI32(height)
            w.appendArray(states)
        })
        out.append(WlWriter.encodeMessage(objectId: xsurf.id, opcode: 0) { w in
            w.appendU32(nextSerial())
        })
        sendEvents(ctx.id, wire: out)
    }

    func windowDidRequestClose(_ window: CompositorWindow) {
        guard let ctx = clients[window.clientId] else {
            window.destroyWindow()
            return
        }
        let msg = WlWriter.encodeMessage(objectId: window.toplevelId, opcode: 1)
        sendEvents(ctx.id, wire: msg)
    }

    func windowDidChangeFocus(_ window: CompositorWindow, focused: Bool) {
        guard !window.isPopup, let ctx = clients[window.clientId] else { return }
        var out = Data()
        if let kid = ctx.keyboardId {
            if focused {
                ctx.focusedSurfaceId = window.surfaceId
                out.append(WlWriter.encodeMessage(objectId: kid, opcode: 1) { w in
                    w.appendU32(nextSerial())
                    w.appendU32(window.surfaceId)
                    w.appendArray([])
                })
            } else if ctx.focusedSurfaceId == window.surfaceId {
                ctx.focusedSurfaceId = nil
                out.append(WlWriter.encodeMessage(objectId: kid, opcode: 2) { w in
                    w.appendU32(nextSerial())
                    w.appendU32(window.surfaceId)
                })
            }
        }
        if !focused {
            dismissPopups(ctx)
        }
        sendEvents(ctx.id, wire: out)
    }

    func windowPointerEnter(_ window: CompositorWindow, x: Double, y: Double) {
        guard let ctx = clients[window.clientId], let pid = ctx.pointerId else { return }
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: pid, opcode: 0) { w in
            w.appendU32(nextSerial())
            w.appendU32(window.surfaceId)
            w.appendFixed(x)
            w.appendFixed(y)
        })
        if ctx.seatVersion >= 5 { out.append(WlWriter.encodeMessage(objectId: pid, opcode: 5)) }
        sendEvents(ctx.id, wire: out)
    }

    func windowPointerLeave(_ window: CompositorWindow) {
        guard let ctx = clients[window.clientId], let pid = ctx.pointerId else { return }
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: pid, opcode: 1) { w in
            w.appendU32(nextSerial())
            w.appendU32(window.surfaceId)
        })
        if ctx.seatVersion >= 5 { out.append(WlWriter.encodeMessage(objectId: pid, opcode: 5)) }
        sendEvents(ctx.id, wire: out)
    }

    func windowPointerMove(_ window: CompositorWindow, x: Double, y: Double) {
        guard let ctx = clients[window.clientId], let pid = ctx.pointerId else { return }
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: pid, opcode: 2) { w in
            w.appendU32(timestampMs())
            w.appendFixed(x)
            w.appendFixed(y)
        })
        if ctx.seatVersion >= 5 { out.append(WlWriter.encodeMessage(objectId: pid, opcode: 5)) }
        sendEvents(ctx.id, wire: out)
    }

    func windowPointerButton(_ window: CompositorWindow, linuxButton: UInt32, pressed: Bool) {
        guard let ctx = clients[window.clientId], let pid = ctx.pointerId else { return }
        if pressed && !window.isPopup && !ctx.activePopups.isEmpty {
            dismissPopups(ctx)
        }
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: pid, opcode: 3) { w in
            w.appendU32(nextSerial())
            w.appendU32(timestampMs())
            w.appendU32(linuxButton)
            w.appendU32(pressed ? 1 : 0)
        })
        if ctx.seatVersion >= 5 { out.append(WlWriter.encodeMessage(objectId: pid, opcode: 5)) }
        sendEvents(ctx.id, wire: out)
    }

    func windowPointerScroll(_ window: CompositorWindow, dx: Double, dy: Double) {
        guard let ctx = clients[window.clientId], let pid = ctx.pointerId else { return }
        var out = Data()
        let ts = timestampMs()
        if abs(dy) > 0.01 {
            out.append(WlWriter.encodeMessage(objectId: pid, opcode: 4) { w in
                w.appendU32(ts)
                w.appendU32(0) // vertical_scroll
                w.appendFixed(dy)
            })
        }
        if abs(dx) > 0.01 {
            out.append(WlWriter.encodeMessage(objectId: pid, opcode: 4) { w in
                w.appendU32(ts)
                w.appendU32(1) // horizontal_scroll
                w.appendFixed(dx)
            })
        }
        if !out.isEmpty {
            if ctx.seatVersion >= 5 { out.append(WlWriter.encodeMessage(objectId: pid, opcode: 5)) }
            sendEvents(ctx.id, wire: out)
        }
    }

    func windowKeyEvent(_ window: CompositorWindow, macKeyCode: UInt16, pressed: Bool, modifiers: NSEvent.ModifierFlags) {
        guard let ctx = clients[window.clientId],
              let kid = ctx.keyboardId,
              let linuxKey = KeyMap.linuxKeyCode(fromMacKeyCode: macKeyCode) else { return }

        let mods = KeyMap.xkbModifiers(from: modifiers)
        var out = Data()
        out.append(WlWriter.encodeMessage(objectId: kid, opcode: 3) { w in
            w.appendU32(nextSerial())
            w.appendU32(timestampMs())
            w.appendU32(linuxKey)
            w.appendU32(pressed ? 1 : 0)
        })
        out.append(WlWriter.encodeMessage(objectId: kid, opcode: 4) { w in
            w.appendU32(nextSerial())
            w.appendU32(mods.depressed)
            w.appendU32(0)
            w.appendU32(mods.locked)
            w.appendU32(0)
        })
        sendEvents(ctx.id, wire: out)
    }

    func windowModifiersChanged(_ window: CompositorWindow, modifiers: NSEvent.ModifierFlags) {
        guard let ctx = clients[window.clientId], let kid = ctx.keyboardId else { return }
        let mods = KeyMap.xkbModifiers(from: modifiers)
        let msg = WlWriter.encodeMessage(objectId: kid, opcode: 4) { w in
            w.appendU32(nextSerial())
            w.appendU32(mods.depressed)
            w.appendU32(0)
            w.appendU32(mods.locked)
            w.appendU32(0)
        }
        sendEvents(ctx.id, wire: msg)
    }
}
