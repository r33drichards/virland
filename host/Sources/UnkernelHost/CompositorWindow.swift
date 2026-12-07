import AppKit
import Metal
import QuartzCore

protocol CompositorWindowDelegate: AnyObject {
    func windowDidRequestResize(_ window: CompositorWindow, width: Int32, height: Int32, liveResize: Bool)
    func windowDidRequestClose(_ window: CompositorWindow)
    func windowDidChangeFocus(_ window: CompositorWindow, focused: Bool)
    func windowPointerEnter(_ window: CompositorWindow, x: Double, y: Double)
    func windowPointerLeave(_ window: CompositorWindow)
    func windowPointerMove(_ window: CompositorWindow, x: Double, y: Double)
    func windowPointerButton(_ window: CompositorWindow, linuxButton: UInt32, pressed: Bool)
    func windowPointerScroll(_ window: CompositorWindow, dx: Double, dy: Double)
    func windowKeyEvent(_ window: CompositorWindow, macKeyCode: UInt16, pressed: Bool, modifiers: NSEvent.ModifierFlags)
    func windowModifiersChanged(_ window: CompositorWindow, modifiers: NSEvent.ModifierFlags)
}

/// Custom NSWindow subclass so borderless CSD windows and popups can become key
/// and receive keyboard input cleanly.
final class VgpuNSWindow: NSWindow {
    var allowKeyWindow = true
    override var canBecomeKey: Bool { allowKeyWindow }
    override var canBecomeMain: Bool { allowKeyWindow }
}

final class MetalSurfaceView: NSView {
    let metalLayer = CAMetalLayer()
    weak var owner: CompositorWindow?
    private var trackingArea: NSTrackingArea?
    var lastMouseDownEvent: NSEvent?
    private var lastModifierFlags: NSEvent.ModifierFlags = []

    init(frame: NSRect, device: MTLDevice) {
        super.init(frame: frame)
        self.wantsLayer = true
        self.layerContentsPlacement = .topLeft
        self.layer = metalLayer
        metalLayer.device = device
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.displaySyncEnabled = true
        metalLayer.isOpaque = false
        metalLayer.contentsGravity = .topLeft
        metalLayer.actions = [
            "bounds": NSNull(),
            "position": NSNull(),
            "contents": NSNull(),
            "contentsScale": NSNull(),
            "drawableSize": NSNull(),
        ]
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var acceptsFirstResponder: Bool { true }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        updateDrawableSize()
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        updateDrawableSize()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let ta = trackingArea {
            removeTrackingArea(ta)
        }
        let opts: NSTrackingArea.Options = [
            .mouseEnteredAndExited,
            .mouseMoved,
            .activeAlways,
            .inVisibleRect
        ]
        let ta = NSTrackingArea(rect: bounds, options: opts, owner: self, userInfo: nil)
        addTrackingArea(ta)
        trackingArea = ta
    }

    func updateDrawableSize() {
        let scale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
        let w = max(1.0, round(bounds.width * scale))
        let h = max(1.0, round(bounds.height * scale))
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        metalLayer.contentsScale = scale
        metalLayer.drawableSize = CGSize(width: w, height: h)
        CATransaction.commit()
    }

    private func waylandPoint(from event: NSEvent) -> (Double, Double) {
        let pt = convert(event.locationInWindow, from: nil)
        let wx = Double(pt.x)
        let wy = Double(bounds.height - pt.y)
        return (wx, wy)
    }

    override func mouseEntered(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerEnter(owner!, x: x, y: y)
    }

    override func mouseExited(with event: NSEvent) {
        owner?.delegate?.windowPointerLeave(owner!)
    }

    override func mouseMoved(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
    }

    override func mouseDragged(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
    }

    override func rightMouseDragged(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
    }

    override func mouseDown(with event: NSEvent) {
        lastMouseDownEvent = event
        window?.makeFirstResponder(self)
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x110, pressed: true) // BTN_LEFT
    }

    override func mouseUp(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x110, pressed: false)
    }

    override func rightMouseDown(with event: NSEvent) {
        lastMouseDownEvent = event
        window?.makeFirstResponder(self)
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x111, pressed: true) // BTN_RIGHT
    }

    override func rightMouseUp(with event: NSEvent) {
        let (x, y) = waylandPoint(from: event)
        owner?.delegate?.windowPointerMove(owner!, x: x, y: y)
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x111, pressed: false)
    }

    override func otherMouseDown(with event: NSEvent) {
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x112, pressed: true) // BTN_MIDDLE
    }

    override func otherMouseUp(with event: NSEvent) {
        owner?.delegate?.windowPointerButton(owner!, linuxButton: 0x112, pressed: false)
    }

    override func scrollWheel(with event: NSEvent) {
        let scale: Double = event.hasPreciseScrollingDeltas ? 1.0 : 12.0
        let dy = -Double(event.scrollingDeltaY) * scale
        let dx = -Double(event.scrollingDeltaX) * scale
        owner?.delegate?.windowPointerScroll(owner!, dx: dx, dy: dy)
    }

    override func keyDown(with event: NSEvent) {
        // Wayland clients handle key repeat client-side via wl_keyboard.repeat_info.
        if event.isARepeat { return }
        owner?.delegate?.windowKeyEvent(owner!, macKeyCode: event.keyCode, pressed: true, modifiers: event.modifierFlags)
    }

    override func keyUp(with event: NSEvent) {
        owner?.delegate?.windowKeyEvent(owner!, macKeyCode: event.keyCode, pressed: false, modifiers: event.modifierFlags)
    }

    override func flagsChanged(with event: NSEvent) {
        let flags = event.modifierFlags
        let keyCode = event.keyCode
        let isPressed: Bool
        switch keyCode {
        case 0x38, 0x3C: isPressed = flags.contains(.shift)
        case 0x3B, 0x3E: isPressed = flags.contains(.control)
        case 0x3A, 0x3D: isPressed = flags.contains(.option)
        case 0x37, 0x36: isPressed = flags.contains(.command)
        case 0x39:       isPressed = flags.contains(.capsLock)
        default:
            owner?.delegate?.windowModifiersChanged(owner!, modifiers: flags)
            lastModifierFlags = flags
            return
        }
        lastModifierFlags = flags
        owner?.delegate?.windowKeyEvent(owner!, macKeyCode: keyCode, pressed: isPressed, modifiers: flags)
    }
}

/// Native macOS NSWindow backed by a CAMetalLayer hosting a Wayland toplevel or popup surface.
final class CompositorWindow: NSObject, NSWindowDelegate {
    let clientId: UInt32
    let surfaceId: UInt32
    let toplevelId: UInt32
    let isPopup: Bool

    let window: VgpuNSWindow
    let metalView: MetalSurfaceView
    weak var delegate: CompositorWindowDelegate?
    weak var parentWindow: CompositorWindow?

    var stagingTexture: MTLTexture?
    /// Presents that may wait in -[CAMetalLayer nextDrawable] run here, in
    /// order, instead of blocking the main thread (see GpuHost.presentTexture).
    let presentQueue = DispatchQueue(label: "vgpu.present", qos: .userInteractive)
    private(set) var isBorderlessCSD = false
    private(set) var isMaximized = false
    private var savedFrameBeforeMaximize: NSRect?

    // CSD shadow margin (outer logical size minus xdg_surface window geometry)
    var csdMarginW: Int = 0
    var csdMarginH: Int = 0

    private var suppressResizeConfigure = false
    private var inLiveResize = false
    private var closed = false
    private var hasShown = false
    private var resizeMonitor: Any?

    init(clientId: UInt32,
         surfaceId: UInt32,
         toplevelId: UInt32,
         device: MTLDevice,
         initialWidth: Int = 640,
         initialHeight: Int = 480,
         title: String = "Linux Wayland Window",
         borderlessCSD: Bool = false,
         isPopup: Bool = false) {
        self.clientId = clientId
        self.surfaceId = surfaceId
        self.toplevelId = toplevelId
        self.isPopup = isPopup
        self.isBorderlessCSD = borderlessCSD || isPopup

        let rect = NSRect(x: 160, y: 160, width: max(32, initialWidth), height: max(32, initialHeight))
        let style: NSWindow.StyleMask = (borderlessCSD || isPopup)
            ? [.borderless]
            : [.titled, .closable, .miniaturizable, .resizable]

        self.window = VgpuNSWindow(contentRect: rect, styleMask: style, backing: .buffered, defer: false)
        self.metalView = MetalSurfaceView(frame: NSRect(origin: .zero, size: rect.size), device: device)
        super.init()

        metalView.owner = self
        window.contentView = metalView
        window.title = title
        window.delegate = self
        window.acceptsMouseMovedEvents = true
        window.isReleasedWhenClosed = false

        if isBorderlessCSD {
            applyBorderlessStyle()
        } else {
            metalView.metalLayer.isOpaque = true
            window.isOpaque = true
        }

        if isPopup {
            window.level = .popUpMenu
            window.allowKeyWindow = false
            window.hasShadow = false
        } else {
            window.center()
        }
    }

    var metalLayer: CAMetalLayer { metalView.metalLayer }

    private func applyBorderlessStyle() {
        window.styleMask = [.borderless]
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        metalView.metalLayer.isOpaque = false
    }

    func enableBorderlessCSD() {
        guard !isBorderlessCSD else { return }
        isBorderlessCSD = true
        let contentFrame = window.contentRect(forFrameRect: window.frame)
        suppressResizeConfigure = true
        applyBorderlessStyle()
        window.setFrame(contentFrame, display: true)
        suppressResizeConfigure = false
        metalView.updateDrawableSize()
    }

    func setTitle(_ title: String) {
        window.title = title.isEmpty ? "Linux Wayland Window" : title
    }

    func ensureShown(logicalWidth: Int, logicalHeight: Int) {
        guard !closed else { return }
        let targetW = max(16, logicalWidth)
        let targetH = max(16, logicalHeight)
        if !hasShown {
            hasShown = true
            suppressResizeConfigure = true
            window.setContentSize(NSSize(width: targetW, height: targetH))
            if !isPopup {
                window.center()
            }
            suppressResizeConfigure = false
            metalView.updateDrawableSize()
            if isPopup {
                window.orderFront(nil)
            } else {
                window.makeKeyAndOrderFront(nil)
                window.makeFirstResponder(metalView)
                NSApp.activate(ignoringOtherApps: true)
            }
        } else if !inLiveResize {
            let cur = window.contentLayoutRect.size
            if abs(Int(cur.width) - targetW) > 1 || abs(Int(cur.height) - targetH) > 1 {
                if !window.inLiveResize {
                    suppressResizeConfigure = true
                    if isBorderlessCSD {
                        // Keep top-left corner anchored while resizing CSD window
                        var frame = window.frame
                        let oldTop = frame.origin.y + frame.size.height
                        frame.size = NSSize(width: targetW, height: targetH)
                        frame.origin.y = oldTop - frame.size.height
                        window.setFrame(frame, display: true)
                    } else {
                        window.setContentSize(NSSize(width: targetW, height: targetH))
                    }
                    suppressResizeConfigure = false
                    metalView.updateDrawableSize()
                }
            }
        }
    }

    func positionPopup(relativeTo parent: CompositorWindow,
                       parentGeomX: Int,
                       parentGeomY: Int,
                       relX: Int,
                       relY: Int,
                       logicalW: Int,
                       logicalH: Int) {
        guard !closed else { return }
        self.parentWindow = parent
        let parentContent = parent.window.contentRect(forFrameRect: parent.window.frame)
        // Wayland coordinates are top-left relative to parent's window geometry
        let screenX = parentContent.origin.x + CGFloat(parentGeomX + relX)
        let parentTopY = parentContent.origin.y + parentContent.size.height
        let screenY = parentTopY - CGFloat(parentGeomY + relY) - CGFloat(logicalH)

        let frame = NSRect(x: screenX, y: screenY, width: CGFloat(max(16, logicalW)), height: CGFloat(max(16, logicalH)))
        suppressResizeConfigure = true
        window.setFrame(frame, display: true)
        suppressResizeConfigure = false
        metalView.updateDrawableSize()

        if !hasShown {
            hasShown = true
            parent.window.addChildWindow(window, ordered: .above)
            window.orderFront(nil)
        }
    }

    func beginInteractiveMove() {
        guard let ev = metalView.lastMouseDownEvent else { return }
        window.performDrag(with: ev)
    }

    func beginInteractiveResize(edges: UInt32) {
        if let mon = resizeMonitor {
            NSEvent.removeMonitor(mon)
            resizeMonitor = nil
        }
        let startMouse = NSEvent.mouseLocation
        let startFrame = window.frame
        let startGeomW = max(100, Int(startFrame.width) - csdMarginW)
        let startGeomH = max(80, Int(startFrame.height) - csdMarginH)
        let hasTop    = (edges & 1) != 0
        let hasBottom = (edges & 2) != 0
        let hasLeft   = (edges & 4) != 0
        let hasRight  = (edges & 8) != 0

        inLiveResize = true
        metalLayer.presentsWithTransaction = true
        resizeMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDragged, .leftMouseUp]) { [weak self] event in
            guard let self = self else { return event }
            let cur = NSEvent.mouseLocation
            let dx = Int(cur.x - startMouse.x)
            let dy = Int(cur.y - startMouse.y) // macOS screen Y increases upward

            var newGeomW = startGeomW
            var newGeomH = startGeomH
            if hasRight  { newGeomW = max(200, startGeomW + dx) }
            if hasLeft   { newGeomW = max(200, startGeomW - dx) }
            if hasBottom { newGeomH = max(160, startGeomH - dy) }
            if hasTop    { newGeomH = max(160, startGeomH + dy) }

            let newOuterW = CGFloat(newGeomW + self.csdMarginW)
            let newOuterH = CGFloat(newGeomH + self.csdMarginH)
            var frame = startFrame
            frame.size = NSSize(width: newOuterW, height: newOuterH)
            if hasLeft {
                frame.origin.x = startFrame.maxX - newOuterW
            }
            if hasBottom {
                frame.origin.y = startFrame.maxY - newOuterH
            }

            self.suppressResizeConfigure = true
            self.window.setFrame(frame, display: true)
            self.suppressResizeConfigure = false
            self.metalView.updateDrawableSize()

            if event.type == .leftMouseUp {
                self.inLiveResize = false
                self.metalLayer.presentsWithTransaction = false
                if let mon = self.resizeMonitor {
                    NSEvent.removeMonitor(mon)
                    self.resizeMonitor = nil
                }
                self.delegate?.windowDidRequestResize(self, width: Int32(newGeomW), height: Int32(newGeomH), liveResize: false)
            } else {
                self.delegate?.windowDidRequestResize(self, width: Int32(newGeomW), height: Int32(newGeomH), liveResize: true)
            }
            return nil
        }
    }

    func setMaximized(_ maximized: Bool) {
        guard !isPopup else { return }
        if maximized && !isMaximized {
            savedFrameBeforeMaximize = window.frame
            isMaximized = true
            if let screenFrame = (window.screen ?? NSScreen.main)?.visibleFrame {
                suppressResizeConfigure = true
                window.setFrame(screenFrame, display: true)
                suppressResizeConfigure = false
                metalView.updateDrawableSize()
                delegate?.windowDidRequestResize(
                    self,
                    width: Int32(max(100, Int(screenFrame.width) - csdMarginW)),
                    height: Int32(max(80, Int(screenFrame.height) - csdMarginH)),
                    liveResize: false
                )
            }
        } else if !maximized && isMaximized {
            isMaximized = false
            if let saved = savedFrameBeforeMaximize {
                suppressResizeConfigure = true
                window.setFrame(saved, display: true)
                suppressResizeConfigure = false
                metalView.updateDrawableSize()
                delegate?.windowDidRequestResize(
                    self,
                    width: Int32(max(100, Int(saved.width) - csdMarginW)),
                    height: Int32(max(80, Int(saved.height) - csdMarginH)),
                    liveResize: false
                )
            }
        }
    }

    func setMinimized() {
        guard !isPopup else { return }
        window.miniaturize(nil)
    }

    func destroyWindow() {
        guard !closed else { return }
        closed = true
        if let mon = resizeMonitor {
            NSEvent.removeMonitor(mon)
            resizeMonitor = nil
        }
        if let parent = parentWindow {
            parent.window.removeChildWindow(window)
            parentWindow = nil
        }
        window.delegate = nil
        window.orderOut(nil)
        window.close()
    }

    // MARK: - NSWindowDelegate

    func windowWillStartLiveResize(_ notification: Notification) {
        inLiveResize = true
        metalLayer.presentsWithTransaction = true
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        inLiveResize = false
        metalLayer.presentsWithTransaction = false
        metalView.updateDrawableSize()
        let sz = metalView.bounds.size
        let geomW = max(1, Int(sz.width) - csdMarginW)
        let geomH = max(1, Int(sz.height) - csdMarginH)
        delegate?.windowDidRequestResize(self, width: Int32(geomW), height: Int32(geomH), liveResize: false)
    }

    func windowDidResize(_ notification: Notification) {
        metalView.updateDrawableSize()
        guard !suppressResizeConfigure else { return }
        let sz = metalView.bounds.size
        let geomW = max(1, Int(sz.width) - csdMarginW)
        let geomH = max(1, Int(sz.height) - csdMarginH)
        delegate?.windowDidRequestResize(self, width: Int32(geomW), height: Int32(geomH), liveResize: inLiveResize)
    }

    func windowDidChangeBackingProperties(_ notification: Notification) {
        metalView.updateDrawableSize()
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        delegate?.windowDidRequestClose(self)
        return false
    }

    func windowDidBecomeKey(_ notification: Notification) {
        delegate?.windowDidChangeFocus(self, focused: true)
    }

    func windowDidResignKey(_ notification: Notification) {
        delegate?.windowDidChangeFocus(self, focused: false)
    }
}
