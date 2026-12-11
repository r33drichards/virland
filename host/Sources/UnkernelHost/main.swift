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
    let desktop: Bool?
    let x: Double?
    let y: Double?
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

private func runDiskOperation(_ operation: () throws -> Void) -> Never {
    do {
        try operation()
    } catch {
        fputs(error.localizedDescription + "\n", stderr)
        exit(1)
    }
    exit(0)
}

private func withStoppedGuestDisk(_ source: String, _ operation: () throws -> Void) throws {
    // The control socket can close just before the Node child exits
    // and releases its inherited file descriptor.
    let lock = try lockGuestDisk(source, wait: 8)
    defer { close(lock) }
    try operation()
}

private func checkDiskOperation(_ result: Int32, _ description: String) throws {
    guard result != 0 else { return }
    let error = errno
    throw NSError(domain: NSPOSIXErrorDomain, code: Int(error), userInfo: [
        NSLocalizedDescriptionKey: "\(description): \(String(cString: strerror(error)))"
    ])
}

private func cloneImage(_ source: String, to destination: String) throws {
    let image = URL(fileURLWithPath: source).resolvingSymlinksInPath().path
    let flags = copyfile_flags_t(COPYFILE_CLONE | COPYFILE_DATA_SPARSE)
    try checkDiskOperation(copyfile(image, destination, nil, flags), "Could not copy the disk image")
}

private func cloneGuestDisk(_ source: String, to destination: String) throws {
    let directory = URL(fileURLWithPath: source).deletingLastPathComponent().path
    try withStoppedGuestDisk(directory) {
        try cloneImage(source, to: destination)
    }
}

private func swapGuest(_ current: String, with replacement: String) throws {
    try withStoppedGuestDisk(current) {
        let result = renameatx_np(AT_FDCWD, current, AT_FDCWD, replacement, UInt32(RENAME_SWAP))
        try checkDiskOperation(result, "Could not replace the instance directory")
    }
}

private func finishGuestShutdown(_ source: String, archive: String? = nil) -> Never {
    runDiskOperation {
        try withStoppedGuestDisk(source) {
            if let archive {
                try FileManager.default.moveItem(atPath: source, toPath: archive)
            }
        }
    }
}

private func runGuest(_ arguments: [String]) -> Never {
    func fail(_ message: String) -> Never {
        let data = try! JSONSerialization.data(withJSONObject: ["type": "error", "message": message])
        FileHandle.standardOutput.write(data + Data([10]))
        exit(1)
    }

    guard arguments.count >= 4 else { fail("Missing Node, guest script, image, or state path.") }
    do {
        let lock = try lockGuestDisk(arguments[3])
        // The managed supervisor also passes the lock to the VM process.
        setenv("VIRLAND_LOCK_FD", String(lock), 1)
    }
    catch { fail(error.localizedDescription) }

    // Keep the file descriptor open across exec. The lock lasts as long as
    // the Node process that owns the disk, even after the window closes.
    var argv = arguments.map { strdup($0) } + [nil]
    _ = argv.withUnsafeMutableBufferPointer { execv(arguments[0], $0.baseAddress!) }
    fail("Could not start Node.")
}

private final class GuestWindow {
    static let modifierKeys: Set<UInt32> = [29, 42, 54, 56, 97, 100, 125, 126]

    let key: String
    let native: CompositorWindow
    let desktop: Bool
    let pixels = CALayer()
    private let pointer = CALayer()
    private var pointerPosition: CGPoint?
    var heldKeys = Set<UInt32>()
    var heldButtons = Set<UInt32>()
    var heldModifiers: [UInt32] { Array(heldKeys.intersection(Self.modifierKeys)) }

    init(key: String, native: CompositorWindow, desktop: Bool) {
        self.key = key
        self.native = native
        self.desktop = desktop
        pixels.frame = native.metalLayer.bounds
        pixels.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        pixels.contentsGravity = .resize
        native.metalLayer.addSublayer(pixels)

        let cursor = NSCursor.arrow
        pointer.contents = cursor.image.cgImage(forProposedRect: nil, context: nil, hints: nil)
        pointer.bounds = CGRect(origin: .zero, size: cursor.image.size)
        pointer.anchorPoint = CGPoint(x: cursor.hotSpot.x / cursor.image.size.width,
                                      y: 1 - cursor.hotSpot.y / cursor.image.size.height)
        pointer.isHidden = true
        native.metalLayer.addSublayer(pointer)
    }

    func show(_ image: CGImage) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        pixels.contents = image
        layoutPointer()
        CATransaction.commit()
    }

    func showPointer(_ position: CGPoint?) {
        pointerPosition = position
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layoutPointer()
        CATransaction.commit()
    }

    private func layoutPointer() {
        guard let position = pointerPosition else {
            pointer.isHidden = true
            return
        }
        let bounds = native.metalLayer.bounds
        pointer.position = CGPoint(x: bounds.minX + position.x * bounds.width,
                                   y: bounds.minY + (1 - position.y) * bounds.height)
        pointer.isHidden = false
    }
}

private final class UnkernelApp: NSObject, NSApplicationDelegate, NSWindowDelegate, CompositorWindowDelegate {
    private let commands = Pipe()
    private let guest = Process()
    private let desktopMode = CommandLine.arguments.dropFirst(5).contains("--desktop")
    private let managed = CommandLine.arguments.dropFirst(5).first == "--managed"
    let startsDetached = CommandLine.arguments.dropFirst(5).contains("--headless")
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
    private var requestedCopy: (window: String, changeCount: Int, deadline: TimeInterval)?
    private var shortcutMonitor: Any?

    func applicationDidFinishLaunching(_ notification: Notification) {
        if !startsDetached {
            guard let device = MTLCreateSystemDefaultDevice() else {
                NSAlert(error: NSError(domain: "Virland", code: 1, userInfo: [
                    NSLocalizedDescriptionKey: "A Metal device is required to open a Virland window."
                ])).runModal()
                NSApp.terminate(nil)
                return
            }
            self.device = device
        }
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

        let editItem = NSMenuItem()
        let editMenu = NSMenu(title: "Edit")
        for (title, action, key, terminal) in [
            ("Copy", #selector(copyFromGuest(_:)), "c", false),
            ("Paste", #selector(pasteIntoGuest(_:)), "v", false),
            ("Copy from Terminal", #selector(copyFromGuest(_:)), "c", true),
            ("Paste in Terminal", #selector(pasteIntoGuest(_:)), "v", true),
        ] {
            let command = editMenu.addItem(withTitle: title, action: action, keyEquivalent: key)
            command.keyEquivalentModifierMask = terminal ? [.command, .shift] : [.command]
            command.target = self
        }
        editItem.submenu = editMenu
        menu.addItem(editItem)

        let windowItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(.separator())
        windowItem.submenu = windowMenu
        menu.addItem(windowItem)
        NSApp.windowsMenu = windowMenu
        NSApp.mainMenu = menu
        shortcutMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, event.modifierFlags.contains(.command), let window = self.focusedGuestWindow,
                  event.window == nil || event.window === window.native.window else { return event }
            if NSApp.mainMenu?.performKeyEquivalent(with: event) == true { return nil }
            if !event.isARepeat {
                self.windowKeyEvent(window.native, macKeyCode: event.keyCode, pressed: true,
                                    modifiers: event.modifierFlags)
            }
            return nil
        }
        if !startsDetached && !CommandLine.arguments.contains("--on-demand") {
            startup.center()
            startup.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
        }
        startGuest()
    }

    private func startGuest() {
        let frames = Pipe()
        guest.executableURL = Bundle.main.executableURL
        guest.arguments = ["--guest"] + CommandLine.arguments.dropFirst()
        var environment = ProcessInfo.processInfo.environment
        environment["VIRLAND_WINDOW_HOST"] = "1"
        guest.environment = environment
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
                let hadData = autoreleasepool { () -> Bool in
                    let bytes = frames.fileHandleForReading.availableData
                    guard !bytes.isEmpty else { return false }
                    DispatchQueue.main.sync {
                        autoreleasepool { self?.receive(bytes) }
                    }
                    return true
                }
                if !hadData { break }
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

    private var focusedGuestWindow: GuestWindow? {
        guard let window = NSApp.keyWindow else { return nil }
        return windowByKey.values.first { $0.native.window === window }
    }

    private func clipboardCommand(_ type: String, for window: GuestWindow, sender: NSMenuItem, text: String? = nil) {
        var event: [String: Any] = [
            "type": type,
            "modifiers": window.heldModifiers,
            "terminal": sender.keyEquivalentModifierMask.contains(.shift),
        ]
        event["text"] = text
        send(event, to: window)
    }

    @objc private func copyFromGuest(_ sender: NSMenuItem) {
        guard let window = focusedGuestWindow else {
            NSSound.beep()
            return
        }
        requestedCopy = (window.key, NSPasteboard.general.changeCount, ProcessInfo.processInfo.systemUptime + 5)
        clipboardCommand("copy", for: window, sender: sender)
    }

    @objc private func pasteIntoGuest(_ sender: NSMenuItem) {
        guard let window = focusedGuestWindow,
              let text = NSPasteboard.general.string(forType: .string), !text.isEmpty else {
            NSSound.beep()
            return
        }
        requestedCopy = nil
        clipboardCommand("paste", for: window, sender: sender, text: text)
    }

    private func receiveClipboard(_ payload: Data, window: String) {
        let pasteboard = NSPasteboard.general
        let active = NSApp.isActive && focusedGuestWindow?.key == window
        let requested = requestedCopy.map {
            $0.window == window && $0.changeCount == pasteboard.changeCount
                && $0.deadline >= ProcessInfo.processInfo.systemUptime
        } ?? false
        guard active || requested, let text = String(data: payload, encoding: .utf8) else { return }
        requestedCopy = nil
        pasteboard.clearContents()
        pasteboard.setString(text, forType: .string)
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
            let payload = incoming.prefix(size)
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
                let title = header.title ?? "Linux app"
                if window.native.window.title != title { window.native.setTitle(title) }
                window.show(image)
            } else {
                openWindow(key: key, title: header.title ?? "Linux app", image: image,
                           desktop: header.desktop ?? desktopMode)
            }
        case "window-closed", "window-detached":
            guard let key = header.window, let window = windowByKey[key] else { return }
            if window.native.window.isKeyWindow || !window.heldKeys.isEmpty || !window.heldButtons.isEmpty {
                windowDidChangeFocus(window.native, focused: false)
            }
            if requestedCopy?.window == key { requestedCopy = nil }
            windowByKey.removeValue(forKey: key)
            windowByID.removeValue(forKey: window.native.surfaceId)
            window.native.destroyWindow()
            if startsDetached && windowByKey.isEmpty { NSApp.setActivationPolicy(.accessory) }
        case "focus-window":
            guard let key = header.window, let window = windowByKey[key]?.native.window else { return }
            if window.isMiniaturized { window.deminiaturize(nil) }
            NSApp.activate(ignoringOtherApps: true)
            window.makeKeyAndOrderFront(nil)
        case "pointer":
            if let key = header.window, let x = header.x, let y = header.y {
                windowByKey[key]?.showPointer(CGPoint(x: x, y: y))
            }
        case "pointer-hidden":
            if let key = header.window { windowByKey[key]?.showPointer(nil) }
        case "paste-unavailable":
            NSSound.beep()
        case "clipboard":
            if let window = header.window { receiveClipboard(payload, window: window) }
        case "error":
            showError(header.message ?? "The NixOS guest could not start.")
        case "closed":
            NSApp.terminate(nil)
        default:
            break
        }
    }

    private func openWindow(key: String, title: String, image: CGImage, desktop: Bool) {
        guard let device = device ?? MTLCreateSystemDefaultDevice() else {
            showError("A Metal device is required to open a Virland window.")
            return
        }
        self.device = device
        if startsDetached && windowByKey.isEmpty { NSApp.setActivationPolicy(.regular) }
        let visible = NSScreen.main?.visibleFrame.size ?? NSSize(width: 1280, height: 800)
        let width = min(image.width, Int(visible.width) - 32)
        let height = min(image.height, Int(visible.height) - 48)
        let native = CompositorWindow(clientId: 0, surfaceId: nextID, toplevelId: 0, device: device,
                                      initialWidth: width, initialHeight: height, title: title)
        let window = GuestWindow(key: key, native: native, desktop: desktop)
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
        if startsDetached && windowByKey.isEmpty {
            fputs(message + "\n", stderr)
        } else {
            startup.makeKeyAndOrderFront(nil)
        }
    }

    private func guestExited(_ code: Int32) {
        if terminating {
            NSApp.reply(toApplicationShouldTerminate: true)
        } else if code == 0 || (startsDetached && windowByKey.isEmpty) {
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
        guard let guestWindow = windowByID[window.surfaceId] else { return }
        if guestWindow.desktop {
            NSApp.terminate(nil)
        } else {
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
        let isModifier = GuestWindow.modifierKeys.contains(code) || code == 58
        if pressed && modifiers.contains(.command) && !isModifier {
            // AppKit can consume the key-up event for Command shortcuts.
            // Send the complete guest shortcut while handling the key down.
            send(["type": "shortcut", "code": code, "modifiers": guestWindow.heldModifiers,
                  "shift": modifiers.contains(.shift), "option": modifiers.contains(.option)], to: guestWindow)
            return
        }
        if pressed {
            guestWindow.heldKeys.insert(code)
        } else if guestWindow.heldKeys.remove(code) == nil {
            return
        }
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

    func applicationWillTerminate(_ notification: Notification) {
        if let shortcutMonitor { NSEvent.removeMonitor(shortcutMonitor) }
    }
}

signal(SIGPIPE, SIG_IGN)
switch CommandLine.arguments.dropFirst().first {
case "--guest":
    runGuest(Array(CommandLine.arguments.dropFirst(2)))
case "--archive-guest":
    guard CommandLine.arguments.count == 4 else { exit(2) }
    finishGuestShutdown(CommandLine.arguments[2], archive: CommandLine.arguments[3])
case "--wait-for-guest-disk":
    guard CommandLine.arguments.count == 3 else { exit(2) }
    finishGuestShutdown(CommandLine.arguments[2])
case "--clone-guest-disk":
    guard CommandLine.arguments.count == 4 else { exit(2) }
    runDiskOperation { try cloneGuestDisk(CommandLine.arguments[2], to: CommandLine.arguments[3]) }
case "--clone-image":
    guard CommandLine.arguments.count == 4 else { exit(2) }
    runDiskOperation { try cloneImage(CommandLine.arguments[2], to: CommandLine.arguments[3]) }
case "--swap-guest":
    guard CommandLine.arguments.count == 4 else { exit(2) }
    runDiskOperation { try swapGuest(CommandLine.arguments[2], with: CommandLine.arguments[3]) }
default:
    break
}
let application = NSApplication.shared
private let delegate = UnkernelApp()
application.setActivationPolicy(delegate.startsDetached ? .accessory : .regular)
application.delegate = delegate
application.run()
