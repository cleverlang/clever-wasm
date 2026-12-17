// A machine's screen, drawn with Metal, and its keyboard and pointer.
import AppKit
import QuartzCore

/// Shows the newest picture of a machine in a CAMetalLayer, from its own thread. A picture is drawn
/// once: while the guest draws nothing, nothing is drawn here either.
final class Viewport {
    let layer = CAMetalLayer()
    private let lock = NSLock()
    private var visible = false, size = (w: UInt32(1280), h: UInt32(720)), region: Region?, running = true, count: UInt64 = 0

    /// Pictures drawn so far. At most the guest's, and fewer when it is faster than the display.
    var drawn: UInt64 { lock.withLock { count } }
    func show(_ on: Bool) { lock.withLock { visible = on } }
    func resize(_ w: UInt32, _ h: UInt32) { lock.withLock { size = (w, h) } }
    /// The screen to show. The last picture of the old one stays until the new one has its own.
    func show(_ r: Region?) { lock.withLock { region = r } }
    func start() {
        let t = Thread { [self] in loop() }
        t.name = "screen"
        t.qualityOfService = .userInteractive
        t.stackSize = 8 << 20
        t.start()
    }
    func stop() { lock.withLock { running = false } }

    private struct Screen { var gpu: OpaquePointer, screen: OpaquePointer, region: Region }
    private struct Shown: Equatable { var frame: UInt64, w: UInt32, h: UInt32, region: ObjectIdentifier }

    private func open(_ r: Region) -> Screen? {
        guard let gpu = cb_gpu_create(128 << 20) else { log("no Metal device"); return nil }
        ms_set_layer(cb_gpu_shim(gpu), Unmanaged.passUnretained(layer).toOpaque())
        guard let s = cb_screen_create(gpu, r.base + Region.pixels, UInt64(Region.bytes - Region.pixels)) else { cb_gpu_free(gpu); log("framebuffer setup failed"); return nil }
        return Screen(gpu: gpu, screen: s, region: r)
    }

    private func loop() {
        var screen: Screen?, shown: Shown?, last = 0.0
        while lock.withLock({ running }) {
            let (on, s, r) = lock.withLock { (visible, size, region) }
            var drew = false
            if on { autoreleasepool {
                if let r, r !== screen?.region, r.width > 0 {
                    if let old = screen { cb_screen_free(old.screen); cb_gpu_free(old.gpu) }
                    screen = open(r)
                }
                guard let f = screen else { return }
                let now = Shown(frame: f.region.frame, w: s.w, h: s.h, region: ObjectIdentifier(f.region))     // read before the picture: a newer one is drawn next
                guard now != shown, let p = f.region.take() else { return }
                ms_surface_size(cb_gpu_shim(f.gpu), s.w, s.h)
                drew = cb_screen_draw_at(f.screen, UInt64(p.at - Region.pixels), p.w, p.h, p.stride) == 0
                if drew { shown = now; lock.withLock { count += 1 } }
            } }
            let now = CACurrentMediaTime()
            if drew { last = now } else { usleep(!on ? 50_000 : now - last < 1 ? 1_000 : 4_000) }
        }
        if let f = screen { cb_screen_free(f.screen); cb_gpu_free(f.gpu) }
    }
}

class LayerView: NSView {
    let viewport: Viewport
    init(_ v: Viewport) {
        viewport = v
        super.init(frame: .zero)
        wantsLayer = true
        layerContentsRedrawPolicy = .never
    }
    required init?(coder: NSCoder) { fatalError() }
    override func makeBackingLayer() -> CALayer {
        viewport.layer.isOpaque = true
        viewport.layer.backgroundColor = CGColor(srgbRed: 0.02, green: 0.02, blue: 0.03, alpha: 1)
        return viewport.layer
    }
    override var mouseDownCanMoveWindow: Bool { false }
    func resized() {
        let scale = window?.backingScaleFactor ?? 2
        viewport.layer.contentsScale = scale
        viewport.resize(UInt32(max(1, bounds.width * scale)), UInt32(max(1, bounds.height * scale)))
    }
    override func setFrameSize(_ s: NSSize) { super.setFrameSize(s); resized() }
    override func viewDidChangeBackingProperties() { super.viewDidChangeBackingProperties(); resized() }
    override func viewDidMoveToWindow() { super.viewDidMoveToWindow(); resized() }
}

/// A machine's screen. Keyboard and pointer go to the guest's input devices.
///
/// Command is the guest's Super key. The app keeps a few combinations with the left Command key
/// for itself (`appKeys`); with the right one, or while the keyboard is captured, all go to the guest.
final class MetalView: LayerView {
    weak var workspace: Workspace? { didSet { if workspace !== oldValue { releaseAll(oldValue); window?.invalidateCursorRects(for: self) } } }
    var captured = false { didSet { onCapture?(captured) } }
    var onCapture: ((Bool) -> Void)?
    private var held: Set<Int> = [], observers: [NSObjectProtocol] = []

    override var acceptsFirstResponder: Bool { true }
    override func isAccessibilityElement() -> Bool { true }
    override func accessibilityRole() -> NSAccessibility.Role? { .image }
    override func accessibilityLabel() -> String? { "Screen of \(workspace?.spec.name ?? "no workspace")" }
    override func resized() {
        super.resized()
        workspace?.applyResolution(bounds.size)
    }
    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        observers.forEach(NotificationCenter.default.removeObserver)
        observers = []
        guard let w = window else { return }
        observers.append(NotificationCenter.default.addObserver(forName: NSWindow.didResignKeyNotification, object: w, queue: .main) { [weak self] _ in self.map { $0.releaseAll($0.workspace) } })
    }

    private static let keys: [UInt16: Int] = [
        0: 30, 1: 31, 2: 32, 3: 33, 4: 35, 5: 34, 6: 44, 7: 45, 8: 46, 9: 47, 10: 86, 11: 48, 12: 16, 13: 17, 14: 18, 15: 19, 16: 21, 17: 20, 18: 2, 19: 3, 20: 4,
        21: 5, 22: 7, 23: 6, 24: 13, 25: 10, 26: 8, 27: 12, 28: 9, 29: 11, 30: 27, 31: 24, 32: 22, 33: 26, 34: 23, 35: 25, 36: 28, 37: 38, 38: 36, 39: 40,
        40: 37, 41: 39, 42: 43, 43: 51, 44: 53, 45: 49, 46: 50, 47: 52, 48: 15, 49: 57, 50: 41, 51: 14, 53: 1, 123: 105, 124: 106, 125: 108, 126: 103,
        56: 42, 60: 54, 59: 29, 62: 97, 58: 56, 61: 100, 57: 58, 55: 125, 54: 126,
        122: 59, 120: 60, 99: 61, 118: 62, 96: 63, 97: 64, 98: 65, 100: 66, 101: 67, 109: 68, 103: 87, 111: 88, 105: 183, 107: 184, 113: 185, 106: 186,
        114: 110, 115: 102, 119: 107, 116: 104, 121: 109, 117: 111,
        // the keypad: its digits are sent as the digits above the letters, whatever Num Lock says
        82: 11, 83: 2, 84: 3, 85: 4, 86: 5, 87: 6, 88: 7, 89: 8, 91: 9, 92: 10, 65: 83, 67: 55, 69: 78, 75: 98, 76: 96, 78: 74, 81: 13]
    /// Each modifier has a bit of its own for the left and the right key.
    private static let sides: [UInt16: UInt] = [56: 0x2, 60: 0x4, 59: 0x1, 62: 0x2000, 58: 0x20, 61: 0x40, 55: 0x8, 54: 0x10]
    static let appKeys: Set<String> = ["n", "d", "\\", "q", "h", "1", "2", "3", "4", "5", "6", "7", "8", "9", ",", "m"]

    private var grabs: Bool { workspace.map { $0.phase == .running && $0.screen.w > 0 && $0.inputs & 1 != 0 } ?? false }
    private func key(_ code: Int, _ down: Bool) {
        guard down != held.contains(code) else { return }
        if down { held.insert(code) } else { held.remove(code) }
        workspace?.event(0, 1, code, down ? 1 : 0)
        workspace?.event(0, 0, 0, 0)
    }
    /// The release of a held key goes to whatever has the focus next: let go of them here.
    private func releaseAll(_ w: Workspace?) {
        for k in held { w?.event(0, 1, k, 0); w?.event(0, 0, 0, 0) }
        held = []
        captured = false
    }
    override func resignFirstResponder() -> Bool { releaseAll(workspace); return super.resignFirstResponder() }

    override func keyDown(with e: NSEvent) {
        guard grabs, let k = Self.keys[e.keyCode] else { super.keyDown(with: e); return }
        if !e.isARepeat { key(k, true) }        // Wayland programs repeat keys themselves
    }
    override func keyUp(with e: NSEvent) { if let k = Self.keys[e.keyCode] { key(k, false) } }
    override func performKeyEquivalent(with e: NSEvent) -> Bool {
        guard grabs, window?.firstResponder === self, let k = Self.keys[e.keyCode] else { return super.performKeyEquivalent(with: e) }
        let flags = e.modifierFlags, name = e.charactersIgnoringModifiers?.lowercased() ?? ""
        guard flags.contains(.command) else { if !e.isARepeat { key(k, true) }; return true }
        if flags.contains(.control), name == "k" { captured.toggle(); return true }
        let right = flags.rawValue & 0x10 != 0
        if !captured, !right, Self.appKeys.contains(name) || flags.contains(.control) { return super.performKeyEquivalent(with: e) }
        if e.isARepeat { return true }
        // macOS reports no release of a key while Command is down
        let tap = { [weak self] in
            guard let self else { return }
            // the clipboard takes a moment, in which Command may have been released
            let lost = !self.held.contains(125) && !self.held.contains(126)
            if lost { self.key(125, true) }
            self.key(k, true); self.key(k, false)
            if lost { self.key(125, false) }
        }
        if name == "v", !flags.contains(.shift), workspace?.spec.guest == .omarchy, let text = NSPasteboard.general.string(forType: .string) {
            workspace?.copyIn(text, tap)        // the Mac's clipboard first, then the guest pastes it
        } else {
            tap()
            if name == "c" || name == "x", workspace?.spec.guest == .omarchy {
                let before = NSPasteboard.general.changeCount
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
                    self?.workspace?.copyOut { s in
                        guard NSPasteboard.general.changeCount == before else { return }
                        NSPasteboard.general.clearContents()
                        NSPasteboard.general.setString(s, forType: .string)
                    }
                }
            }
        }
        return true
    }
    override func flagsChanged(with e: NSEvent) {
        guard grabs else { return }
        if e.keyCode == 57 { key(58, true); key(58, false); return }        // Caps Lock is told once for each change
        if let side = Self.sides[e.keyCode], let k = Self.keys[e.keyCode] { key(k, e.modifierFlags.rawValue & side != 0) }
    }

    // MARK: pointer

    private var touch: Bool { workspace?.touch ?? false }
    private func place(_ p: NSPoint) {
        guard let s = workspace?.screen, s.h > 0 else { return }
        let w = CGFloat(s.w), h = CGFloat(s.h), k = min(bounds.width / w, bounds.height / h)
        let x = (p.x - (bounds.width - w * k) / 2) / (w * k), y = 1 - (p.y - (bounds.height - h * k) / 2) / (h * k)
        workspace?.event(2, 3, 0, Int(max(0, min(1, x)) * 32767))
        workspace?.event(2, 3, 1, Int(max(0, min(1, y)) * 32767))
    }
    private func point(_ e: NSEvent) { place(convert(e.locationInWindow, from: nil)); workspace?.event(2, 0, 0, 0) }
    private func button(_ code: Int, _ down: Int) { workspace?.event(2, 1, code, down); workspace?.event(2, 0, 0, 0) }
    override func updateTrackingAreas() {
        trackingAreas.forEach(removeTrackingArea)
        addTrackingArea(NSTrackingArea(rect: bounds, options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect], owner: self))
    }
    /// The guest draws its own pointer.
    override func resetCursorRects() {
        if let w = workspace, w.spec.guest == .omarchy, w.phase == .running, w.screen.w > 0, w.activity == nil { addCursorRect(bounds, cursor: Self.none) }
    }
    private static let none = NSCursor(image: NSImage(size: NSSize(width: 16, height: 16)), hotSpot: .zero)
    override func mouseMoved(with e: NSEvent) { if !touch { point(e) } }       // a finger in the air is no event
    override func mouseDragged(with e: NSEvent) { point(e) }
    override func mouseDown(with e: NSEvent) { window?.makeFirstResponder(self); point(e); button(0x110, 1) }
    override func mouseUp(with e: NSEvent) { button(0x110, 0) }
    override func rightMouseDown(with e: NSEvent) { if touch { workspace?.press(Phone.back) } else { point(e); button(0x111, 1) } }
    override func rightMouseUp(with e: NSEvent) { if !touch { button(0x111, 0) } }
    override func rightMouseDragged(with e: NSEvent) { if !touch { point(e) } }
    override func otherMouseDown(with e: NSEvent) { if touch { workspace?.press(Phone.home) } else { point(e); button(0x112, 1) } }
    override func otherMouseUp(with e: NSEvent) { if !touch { button(0x112, 0) } }
    override func otherMouseDragged(with e: NSEvent) { if !touch { point(e) } }

    /// Two fingers on the trackpad are one finger on the phone's screen: scrolling drags it.
    private var drag: NSPoint?
    private func scrollFinger(_ e: NSEvent) {
        if e.phase == .began { let p = convert(e.locationInWindow, from: nil); drag = p; place(p); button(0x110, 1) }
        guard var p = drag else { return }
        if e.phase == .ended || e.phase == .cancelled { drag = nil; button(0x110, 0); return }
        p.x += e.scrollingDeltaX; p.y -= e.scrollingDeltaY
        drag = p
        place(p); workspace?.event(2, 0, 0, 0)
    }
    /// The wheel of the guest's mouse. A notch is 120 units; the native kernel takes parts of one.
    private var wheel = (x: 0.0, y: 0.0), fine = (x: 0.0, y: 0.0)
    override func scrollWheel(with e: NSEvent) {
        guard let w = workspace else { return }
        if touch { if e.hasPreciseScrollingDeltas { scrollFinger(e) }; return }
        let unit = e.hasPreciseScrollingDeltas ? 120.0 / 15 : 120
        let dy = e.scrollingDeltaY * unit, dx = -e.scrollingDeltaX * unit
        var sent = false
        func send(_ code: Int, _ rest: inout Double, _ add: Double, _ step: Double) {
            rest += add
            let n = (rest / step).rounded(.towardZero)
            guard n != 0 else { return }
            rest -= n * step
            w.event(1, 2, code, Int(n))
            sent = true
        }
        if w.engine == .hv {
            send(11, &fine.y, dy, 1); send(12, &fine.x, dx, 1)
            send(6, &wheel.x, dx, 120)
        }
        send(8, &wheel.y, dy, 120)
        if sent { w.event(1, 0, 0, 0) }
    }
}

/// Keys of the phone's keyboard device.
enum Phone { static let back = 158, home = 172 }
