import AppKit
import Darwin
import Metal

private struct GuestMessage: Decodable {
    let type: String
    let message: String?
    let window: String?
    let title: String?
    let width: Int?
    let height: Int?
    let bytes: Int?
}

private func lockGuestDisk(_ directory: String, wait: TimeInterval = 0) throws -> Int32 {
    let lockPath = URL(fileURLWithPath: directory, isDirectory: true).appendingPathComponent("data.lock").path
    let lock = open(lockPath, O_CREAT | O_RDWR, 0o600)
    guard lock >= 0 else {
        throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno), userInfo: [
            NSLocalizedDescriptionKey: "Could not open the guest data disk lock."
        ])
    }
    let deadline = ProcessInfo.processInfo.systemUptime + wait
    while flock(lock, LOCK_EX | LOCK_NB) != 0 {
        let error = errno
        if error == EWOULDBLOCK && ProcessInfo.processInfo.systemUptime < deadline {
            Thread.sleep(forTimeInterval: 0.05)
            continue
        }
        close(lock)
        throw NSError(domain: NSPOSIXErrorDomain, code: Int(error), userInfo: [
            NSLocalizedDescriptionKey: "This guest data disk is already in use."
        ])
    }
    return lock
}

private func finishGuestShutdown(_ source: String, archive: String? = nil) -> Never {
    do {
        // The control socket can close just before the Node child exits
        // and releases its inherited file descriptor.
        let lock = try lockGuestDisk(source, wait: 8)
        defer { close(lock) }
        if let archive {
            try FileManager.default.moveItem(atPath: source, toPath: archive)
        }
    } catch {
        fputs(error.localizedDescription + "\n", stderr)
        exit(1)
    }
    exit(0)
}

private func runGuest(_ arguments: [String]) -> Never {
    func fail(_ message: String) -> Never {
        let data = try! JSONSerialization.data(withJSONObject: ["type": "error", "message": message])
        FileHandle.standardOutput.write(data + Data([10]))
        exit(1)
    }

    guard arguments.count >= 4 else { fail("Missing Node, guest script, image, or state path.") }
    do { _ = try lockGuestDisk(arguments[3]) }
    catch { fail(error.localizedDescription) }

    // Keep the file descriptor open across exec. The lock lasts as long as
    // the Node process that owns the disk, even after the window closes.
    var argv = arguments.map { strdup($0) } + [nil]
    _ = argv.withUnsafeMutableBufferPointer { execv(arguments[0], $0.baseAddress!) }
    fail("Could not start Node.")
}

private final class GuestWindow {
    let key: String
    let native: CompositorWindow
    let pixels = CALayer()
    var heldKeys = Set<UInt32>()
    var heldButtons = Set<UInt32>()

    init(key: String, native: CompositorWindow) {
        self.key = key
        self.native = native
        pixels.frame = native.metalLayer.bounds
        pixels.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        pixels.contentsGravity = .resize
        native.metalLayer.addSublayer(pixels)
    }

    func show(_ image: CGImage) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        pixels.contents = image
        CATransaction.commit()
    }
}

private final class UnkernelApp: NSObject, NSApplicationDelegate, NSWindowDelegate, CompositorWindowDelegate {
    private let commands = Pipe()
    private let guest = Process()
    private let desktopMode = CommandLine.arguments.dropFirst(5).contains("--desktop")
    private let managed = CommandLine.arguments.dropFirst(5).first == "--managed"
    private let startup = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 440, height: 150),
                                   styleMask: [.titled, .closable], backing: .buffered, defer: false)
    private let status = NSTextField(wrappingLabelWithString: "Starting NixOS…")
    private var device: MTLDevice?
    private var windowByKey: [String: GuestWindow] = [:]
    private var windowByID: [UInt32: GuestWindow] = [:]
    private var nextID: UInt32 = 1
    private var nextPosition = NSPoint.zero
    private var incoming = Data()
    private var pending: GuestMessage?
    private var terminating = false
    private var showedError = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        guard let device = MTLCreateSystemDefaultDevice() else {
            NSAlert(error: NSError(domain: "Virland", code: 1, userInfo: [
                NSLocalizedDescriptionKey: "A Metal device is required to open a Virland window."
            ])).runModal()
            NSApp.terminate(nil)
            return
        }
        self.device = device
        startup.title = "Virland Unkernel"
        startup.isReleasedWhenClosed = false
        startup.isExcludedFromWindowsMenu = true
        startup.delegate = self
        status.alignment = .center
        status.translatesAutoresizingMaskIntoConstraints = false
        let content = startup.contentView!
        content.addSubview(status)
        NSLayoutConstraint.activate([
            status.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            status.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            status.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor, constant: -48),
        ])

        let menu = NSMenu()
        let item = NSMenuItem()
        item.submenu = NSMenu()
        item.submenu?.addItem(withTitle: "Quit Virland", action: #selector(NSApplication.terminate(_:)),
                              keyEquivalent: "q")
        menu.addItem(item)
        let windowItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(.separator())
        windowItem.submenu = windowMenu
        menu.addItem(windowItem)
        NSApp.windowsMenu = windowMenu
        NSApp.mainMenu = menu
        startup.center()
        startup.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        startGuest()
    }

    private func startGuest() {
        let frames = Pipe()
        guest.executableURL = Bundle.main.executableURL
        guest.arguments = ["--guest"] + CommandLine.arguments.dropFirst()
        guest.standardInput = commands
        guest.standardOutput = frames
        guest.terminationHandler = { [weak self] process in
            DispatchQueue.main.async { self?.guestExited(process.terminationStatus) }
        }
        do {
            try guest.run()
        } catch {
            showError(error.localizedDescription)
            return
        }
        // Drain one chunk at a time so a busy UI applies pipe backpressure
        // instead of accumulating complete desktop frames in the main queue.
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            while true {
                let bytes = frames.fileHandleForReading.availableData
                if bytes.isEmpty { break }
                DispatchQueue.main.sync { self?.receive(bytes) }
            }
        }
    }

    private func send(_ event: [String: Any], to window: GuestWindow) {
        guard guest.isRunning, !terminating else { return }
        var message = event
        message["window"] = window.key
        guard var bytes = try? JSONSerialization.data(withJSONObject: message) else { return }
        bytes.append(10)
        try? commands.fileHandleForWriting.write(contentsOf: bytes)
    }

    private func receive(_ bytes: Data) {
        incoming.append(bytes)
        while !incoming.isEmpty {
            if pending == nil {
                guard let newline = incoming.firstIndex(of: 10) else {
                    if incoming.count > 4096 { invalidFrame() }
                    return
                }
                guard incoming.distance(from: incoming.startIndex, to: newline) <= 4096,
                      let header = try? JSONDecoder().decode(GuestMessage.self, from: incoming[..<newline]),
                      (0...36_000_000).contains(header.bytes ?? 0) else {
                    invalidFrame()
                    return
                }
                incoming.removeFirst(incoming.distance(from: incoming.startIndex, to: newline) + 1)
                pending = header
            }
            guard let header = pending else { return }
            let size = header.bytes ?? 0
            guard incoming.count >= size else { return }
            let payload = Data(incoming.prefix(size))
            incoming.removeFirst(size)
            pending = nil
            handle(header, payload: payload)
        }
    }

    private func invalidFrame() {
        incoming.removeAll()
        pending = nil
        showError("Invalid frame from the Unkernel host process.")
        if guest.isRunning { guest.terminate() }
    }

    private func handle(_ header: GuestMessage, payload: Data) {
        switch header.type {
        case "status":
            status.stringValue = header.message ?? ""
        case "frame":
            guard !terminating, let key = header.window, let width = header.width, let height = header.height,
                  (1...3000).contains(width), (1...3000).contains(height), payload.count == width * height * 4,
                  let provider = CGDataProvider(data: payload as CFData),
                  let image = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                                      bytesPerRow: width * 4, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue),
                                      provider: provider, decode: nil, shouldInterpolate: true,
                                      intent: .defaultIntent) else { return }
            if let window = windowByKey[key] {
                window.native.setTitle(header.title ?? "Linux app")
                window.show(image)
            } else {
                openWindow(key: key, title: header.title ?? "Linux app", image: image)
            }
        case "window-closed":
            guard let key = header.window, let window = windowByKey.removeValue(forKey: key) else { return }
            windowByID.removeValue(forKey: window.native.surfaceId)
            window.native.destroyWindow()
        case "error":
            showError(header.message ?? "The NixOS guest could not start.")
        case "closed":
            NSApp.terminate(nil)
        default:
            break
        }
    }

    private func openWindow(key: String, title: String, image: CGImage) {
        guard let device else { return }
        let visible = NSScreen.main?.visibleFrame.size ?? NSSize(width: 1280, height: 800)
        let width = min(image.width, Int(visible.width) - 32)
        let height = min(image.height, Int(visible.height) - 48)
        let native = CompositorWindow(clientId: 0, surfaceId: nextID, toplevelId: 0, device: device,
                                      initialWidth: width, initialHeight: height, title: title)
        let window = GuestWindow(key: key, native: native)
        windowByKey[key] = window
        windowByID[nextID] = window
        nextID += 1
        native.delegate = self
        native.window.contentMinSize = NSSize(width: 120, height: 90)
        native.window.contentMaxSize = NSSize(width: 2400, height: 1600)
        native.window.collectionBehavior.insert(.fullScreenPrimary)
        window.show(image)
        startup.orderOut(nil)
        native.ensureShown(logicalWidth: width, logicalHeight: height)
        nextPosition = native.window.cascadeTopLeft(from: nextPosition)
        if width != image.width || height != image.height {
            windowDidRequestResize(native, width: Int32(width), height: Int32(height), liveResize: false)
        }
    }

    private func showError(_ message: String) {
        showedError = true
        status.stringValue = message
        startup.makeKeyAndOrderFront(nil)
    }

    private func guestExited(_ code: Int32) {
        if terminating {
            NSApp.reply(toApplicationShouldTerminate: true)
        } else if code == 0 {
            NSApp.terminate(nil)
        } else if !showedError {
            let log = managed ? CommandLine.arguments[4] + "/guest.log" : "build/unkernel/guest.log"
            showError("The Unkernel host exited with status \(code). See \(log).")
        }
    }

    func windowDidRequestResize(_ window: CompositorWindow, width: Int32, height: Int32, liveResize: Bool) {
        guard !liveResize, let guestWindow = windowByID[window.surfaceId] else { return }
        send(["type": "resize", "width": width, "height": height], to: guestWindow)
    }

    func windowDidRequestClose(_ window: CompositorWindow) {
        if desktopMode {
            NSApp.terminate(nil)
        } else if let guestWindow = windowByID[window.surfaceId] {
            send(["type": "close"], to: guestWindow)
        }
    }

    func windowDidChangeFocus(_ window: CompositorWindow, focused: Bool) {
        guard let guestWindow = windowByID[window.surfaceId] else { return }
        if focused {
            send(["type": "focus"], to: guestWindow)
            return
        }
        for code in guestWindow.heldKeys { send(["type": "key", "code": code, "down": false], to: guestWindow) }
        for code in guestWindow.heldButtons { send(["type": "button", "code": code, "down": false], to: guestWindow) }
        guestWindow.heldKeys.removeAll()
        guestWindow.heldButtons.removeAll()
        windowPointerLeave(window)
    }

    func windowPointerEnter(_ window: CompositorWindow, x: Double, y: Double) {
        windowPointerMove(window, x: x, y: y)
    }

    func windowPointerLeave(_ window: CompositorWindow) {
        guard let guestWindow = windowByID[window.surfaceId] else { return }
        send(["type": "leave"], to: guestWindow)
    }

    func windowPointerMove(_ window: CompositorWindow, x: Double, y: Double) {
        let size = window.metalView.bounds.size
        guard size.width > 0, size.height > 0, let guestWindow = windowByID[window.surfaceId] else { return }
        send(["type": "move", "x": x / size.width, "y": y / size.height], to: guestWindow)
    }

    func windowPointerButton(_ window: CompositorWindow, linuxButton: UInt32, pressed: Bool) {
        guard let guestWindow = windowByID[window.surfaceId] else { return }
        if pressed { guestWindow.heldButtons.insert(linuxButton) }
        else { guestWindow.heldButtons.remove(linuxButton) }
        send(["type": "button", "code": linuxButton, "down": pressed], to: guestWindow)
    }

    func windowPointerScroll(_ window: CompositorWindow, dx: Double, dy: Double) {
        guard let guestWindow = windowByID[window.surfaceId] else { return }
        send(["type": "scroll", "x": dx / 12, "y": dy / 12], to: guestWindow)
    }

    func windowKeyEvent(_ window: CompositorWindow, macKeyCode: UInt16, pressed: Bool,
                        modifiers: NSEvent.ModifierFlags) {
        guard let guestWindow = windowByID[window.surfaceId],
              let code = KeyMap.linuxKeyCode(fromMacKeyCode: macKeyCode) else { return }
        if pressed { guestWindow.heldKeys.insert(code) }
        else { guestWindow.heldKeys.remove(code) }
        send(["type": "key", "code": code, "down": pressed], to: guestWindow)
    }

    func windowModifiersChanged(_ window: CompositorWindow, modifiers: NSEvent.ModifierFlags) {}

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        NSApp.terminate(nil)
        return false
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard guest.isRunning else { return .terminateNow }
        terminating = true
        status.stringValue = "Shutting down NixOS…"
        try? commands.fileHandleForWriting.close()
        return .terminateLater
    }
}

signal(SIGPIPE, SIG_IGN)
if CommandLine.arguments.dropFirst().first == "--guest" {
    runGuest(Array(CommandLine.arguments.dropFirst(2)))
}
if CommandLine.arguments.dropFirst().first == "--archive-guest" {
    guard CommandLine.arguments.count == 4 else { exit(2) }
    finishGuestShutdown(CommandLine.arguments[2], archive: CommandLine.arguments[3])
}
if CommandLine.arguments.dropFirst().first == "--wait-for-guest-disk" {
    guard CommandLine.arguments.count == 3 else { exit(2) }
    finishGuestShutdown(CommandLine.arguments[2])
}
let application = NSApplication.shared
private let delegate = UnkernelApp()
application.setActivationPolicy(.regular)
application.delegate = delegate
application.run()
