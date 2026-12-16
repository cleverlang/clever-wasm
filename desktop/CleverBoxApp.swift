// CleverBox: Linux and WebGPU sandboxes in one native window.
//
//   CleverBox.app/Contents/MacOS/CleverBox                normal launch
//   ... --smoke-test [--screenshot DIR]                   run everything once, print a report, exit
//   ... --smoke-test omarchy|omarchy-resume [...]         the same for the Omarchy desktop
//   ... --smoke-test android4|android8 [...]              the same for the Android phone
import AppKit
import SwiftUI

/// Facts about the build, written by tools/build_cleverbox.sh from compiler output.
struct BuildFacts: Decodable {
    var trap_sites = -1, unsafe_blocks = -1, laws_proven = 0, laws_total = 0
    static let shared: BuildFacts = Bundle.main.url(forResource: "build", withExtension: "json")
        .flatMap { try? Data(contentsOf: $0) }.flatMap { try? JSONDecoder().decode(BuildFacts.self, from: $0) } ?? BuildFacts()
    var verified: Bool { trap_sites == 0 && unsafe_blocks == 0 }
}

final class Model: ObservableObject {
    let linux = LinuxMachine(), viewport = Viewport()
    let terminal = TerminalView(frame: NSRect(x: 0, y: 0, width: 640, height: 480))
    private var savedScreen: TerminalScreen?, timer: Timer?
    private var bag: [Any] = []

    init() {
        terminal.onInput = { [linux] in linux.input($0) }
        terminal.onResize = { [linux] in linux.resize($0, $1) }
        linux.onOutput = { [terminal] in terminal.feed($0) }
        linux.onSnapshot = { [weak self] in self?.savedScreen = self?.terminal.screen }
        linux.onRestore = { [weak self] in
            guard let self, var s = self.savedScreen else { return }
            let now = self.terminal.screen
            s.resize(rows: now.rows, cols: now.cols)
            self.terminal.screen = s
            self.linux.resize(now.rows, now.cols)
        }
        // a program that opens /dev/fb0 takes the viewport; closing it gives the demo back
        bag.append(linux.$mode.receive(on: DispatchQueue.main).sink { [weak self] m in
            guard let self else { return }
            self.viewport.framebuffer(self.linux.shared, m)
            if m.w > 0 { self.viewport.source = .framebuffer } else if self.viewport.source == .framebuffer { self.viewport.source = .demo }
        })
    }

    func start() {
        linux.prepare()
        viewport.start()
        viewport.source = .demo
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [linux] _ in linux.sampleMemory() }
    }
    func boot() { start(linux.preset) }
    func start(_ p: Preset, fresh: Bool = false) {
        terminal.screen = TerminalScreen(rows: terminal.screen.rows, cols: terminal.screen.cols)
        if p == linux.preset, !fresh, linux.phase == .ready || linux.phase == .compiling { linux.boot() } else { linux.start(p, fresh: fresh) }
        terminal.window?.makeFirstResponder(terminal)
    }
}

// MARK: - Viewport view

final class MetalView: NSView {
    let viewport: Viewport, linux: LinuxMachine
    init(_ v: Viewport, _ l: LinuxMachine) {
        viewport = v; linux = l
        super.init(frame: .zero)
        wantsLayer = true
        layerContentsRedrawPolicy = .never
    }
    required init?(coder: NSCoder) { fatalError() }
    override func makeBackingLayer() -> CALayer { viewport.layer.isOpaque = true; return viewport.layer }
    override var acceptsFirstResponder: Bool { true }
    override func isAccessibilityElement() -> Bool { true }
    override func accessibilityRole() -> NSAccessibility.Role? { .image }
    override func accessibilityLabel() -> String? { "Metal viewport" }

    private func update() {
        let scale = window?.backingScaleFactor ?? 2
        viewport.layer.contentsScale = scale
        viewport.resize(UInt32(max(1, bounds.width * scale)), UInt32(max(1, bounds.height * scale)))
    }
    override func setFrameSize(_ s: NSSize) { super.setFrameSize(s); update() }
    override func viewDidChangeBackingProperties() { super.viewDidChangeBackingProperties(); update() }
    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        update()
        guard let w = window else { return }
        NotificationCenter.default.addObserver(forName: NSWindow.didResignKeyNotification, object: w, queue: .main) { [weak self] _ in self?.releaseModifiers() }
    }

    // Keyboard and pointer go to the guest's evdev devices while it shows a picture. Command is the
    // guest's Super key then; Command-Q and Command-H stay with the app.
    private static let keys: [UInt16: Int] = [
        0: 30, 1: 31, 2: 32, 3: 33, 4: 35, 5: 34, 6: 44, 7: 45, 8: 46, 9: 47, 11: 48, 12: 16, 13: 17, 14: 18, 15: 19, 16: 21, 17: 20, 18: 2, 19: 3, 20: 4,
        21: 5, 22: 7, 23: 6, 24: 13, 25: 10, 26: 8, 27: 12, 28: 9, 29: 11, 30: 27, 31: 24, 32: 22, 33: 26, 34: 23, 35: 25, 36: 28, 37: 38, 38: 36, 39: 40,
        40: 37, 41: 39, 42: 43, 43: 51, 44: 53, 45: 49, 46: 50, 47: 52, 48: 15, 49: 57, 50: 41, 51: 14, 53: 1, 123: 105, 124: 106, 125: 108, 126: 103,
        56: 42, 60: 54, 59: 29, 62: 97, 58: 56, 61: 100, 57: 58, 55: 125, 54: 126,
        122: 59, 120: 60, 99: 61, 118: 62, 96: 63, 97: 64, 98: 65, 100: 66, 101: 67, 109: 68, 103: 87, 111: 88,
        115: 102, 119: 107, 116: 104, 121: 109, 117: 111]
    private static let modifiers: [UInt16: NSEvent.ModifierFlags] = [
        56: .shift, 60: .shift, 59: .control, 62: .control, 58: .option, 61: .option, 55: .command, 54: .command]
    private var grabs: Bool { viewport.source == .framebuffer && linux.inputMask & 1 != 0 }
    private func key(_ code: UInt16, _ down: Int) {
        guard let k = Self.keys[code] else { return }
        linux.event(0, 1, k, down); linux.event(0, 0, 0, 0)
    }
    override func keyDown(with e: NSEvent) {
        if grabs { if !e.isARepeat { key(e.keyCode, 1) } } else { super.keyDown(with: e) }
    }
    override func keyUp(with e: NSEvent) { key(e.keyCode, 0) }
    override func performKeyEquivalent(with e: NSEvent) -> Bool {
        guard grabs, window?.firstResponder === self, !["q", "h"].contains(e.charactersIgnoringModifiers ?? "") else { return super.performKeyEquivalent(with: e) }
        if !e.isARepeat { key(e.keyCode, 1) }
        // macOS reports no release of a key while Command is down
        if e.modifierFlags.contains(.command) { key(e.keyCode, 0) }
        return true
    }
    override func flagsChanged(with e: NSEvent) {
        if let bit = Self.modifiers[e.keyCode] { key(e.keyCode, e.modifierFlags.contains(bit) ? 1 : 0) }
    }
    /// The release of a held modifier goes to whatever has the focus next: let go of them here.
    private func releaseModifiers() { for k in Self.modifiers.keys { key(k, 0) } }
    override func resignFirstResponder() -> Bool { releaseModifiers(); return super.resignFirstResponder() }
    private func point(_ e: NSEvent) {
        guard viewport.source == .framebuffer, linux.mode.h > 0 else { return }
        let p = convert(e.locationInWindow, from: nil), w = CGFloat(linux.mode.w), h = CGFloat(linux.mode.h), k = min(bounds.width / w, bounds.height / h)
        let x = (p.x - (bounds.width - w * k) / 2) / (w * k), y = 1 - (p.y - (bounds.height - h * k) / 2) / (h * k)
        linux.event(2, 3, 0, Int(max(0, min(1, x)) * 32767)); linux.event(2, 3, 1, Int(max(0, min(1, y)) * 32767)); linux.event(2, 0, 0, 0)
    }
    /// Two fingers on the trackpad are one finger on the phone's screen: scrolling drags it.
    private var drag: NSPoint?
    private func scrollFinger(_ e: NSEvent) {
        let w = CGFloat(linux.mode.w), h = CGFloat(linux.mode.h), k = min(bounds.width / max(1, w), bounds.height / max(1, h))
        func put(_ p: NSPoint) {
            let x = (p.x - (bounds.width - w * k) / 2) / (w * k), y = 1 - (p.y - (bounds.height - h * k) / 2) / (h * k)
            linux.event(2, 3, 0, Int(max(0, min(1, x)) * 32767)); linux.event(2, 3, 1, Int(max(0, min(1, y)) * 32767))
        }
        if e.phase == .began { let p = convert(e.locationInWindow, from: nil); drag = p; put(p); button(0x110, 1) }
        guard var p = drag else { return }
        if e.phase == .ended || e.phase == .cancelled { drag = nil; button(0x110, 0); return }
        p.x += e.scrollingDeltaX; p.y -= e.scrollingDeltaY
        drag = p
        put(p); linux.event(2, 0, 0, 0)
    }
    private func button(_ code: Int, _ down: Int) { linux.event(2, 1, code, down); linux.event(2, 0, 0, 0) }
    override func updateTrackingAreas() {
        trackingAreas.forEach(removeTrackingArea)
        addTrackingArea(NSTrackingArea(rect: bounds, options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect], owner: self))
    }
    override func mouseMoved(with e: NSEvent) { if !linux.touch { point(e) } }       // a finger in the air is no event
    override func mouseDragged(with e: NSEvent) { point(e) }
    override func mouseDown(with e: NSEvent) { window?.makeFirstResponder(self); point(e); button(0x110, 1) }
    override func mouseUp(with e: NSEvent) { button(0x110, 0) }
    override func rightMouseDown(with e: NSEvent) { if linux.touch { linux.press(Phone.back) } else { point(e); button(0x111, 1) } }
    override func rightMouseUp(with e: NSEvent) { if !linux.touch { button(0x111, 0) } }
    override func rightMouseDragged(with e: NSEvent) { if !linux.touch { point(e) } }
    override func otherMouseDown(with e: NSEvent) { if linux.touch { linux.press(Phone.home) } else { point(e); button(0x112, 1) } }
    override func otherMouseUp(with e: NSEvent) { if !linux.touch { button(0x112, 0) } }
    private var wheel = 0.0
    override func scrollWheel(with e: NSEvent) {
        if linux.touch, e.hasPreciseScrollingDeltas { scrollFinger(e); return }
        wheel += e.hasPreciseScrollingDeltas ? e.scrollingDeltaY / 20 : e.scrollingDeltaY
        let clicks = Int(wheel)
        guard clicks != 0 else { return }
        wheel -= Double(clicks)
        linux.event(2, 2, 8, clicks); linux.event(2, 0, 0, 0)
    }
}

/// Keys of the phone's keyboard device.
enum Phone { static let back = 158, home = 172 }

struct Hosted<V: NSView>: NSViewRepresentable {
    let view: V
    func makeNSView(context: Context) -> V { view }
    func updateNSView(_ v: V, context: Context) {}
}

// MARK: - Window

struct Gauge: View {
    let name: String, value: String, help: String
    var body: some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(name).font(.system(size: 10)).foregroundStyle(.secondary)
            Text(value).font(.system(size: 14, weight: .medium, design: .monospaced)).monospacedDigit().lineLimit(1)
        }
        .help(help)
        .accessibilityElement(children: .combine)
    }
}

struct HUD: View {
    @ObservedObject var linux: LinuxMachine
    @ObservedObject var viewport: Viewport
    private func ms(_ v: Double?) -> String { v.map { String(format: $0 < 10 ? "%.2f ms" : "%.1f ms", $0) } ?? "–" }
    var body: some View {
        HStack(spacing: 26) {
            if let d = linux.desktopMs {
                Gauge(name: "Desktop", value: String(format: "%.1f s", d / 1000), help: "From the start of the kernel to a finished desktop. The next launch restores it instead.")
            }
            if linux.resumed, let r = linux.restoreMs {
                Gauge(name: linux.touch ? "Phone restored" : "Desktop restored", value: ms(r), help: "The saved machine, mapped copy-on-write and running again")
            }
            if linux.touch {
                Gauge(name: "First picture", value: ms(linux.pictureMs), help: "From the restore to the first picture on the phone's screen, with its GPU state rebuilt")
                Gauge(name: "Touch to picture", value: ms(linux.touchMs), help: "From a finger going down to the next picture Android shows")
            } else { Gauge(name: "Linux boot", value: ms(linux.bootMs), help: "Kernel entry to shell prompt. Compiling the kernel to machine code happens once per launch and took \(ms(linux.compileMs)).") }
            Gauge(name: "Linux RSS", value: linux.rssMiB > 0 ? String(format: "%.0f MiB", linux.rssMiB) : "–", help: "Resident memory of the Linux sandbox process")
            Gauge(name: "Metal", value: viewport.source == .off ? "off" : String(format: "%.0f FPS", viewport.fps),
                  help: String(format: "Frames shown by the display, from its own timestamps. GPU time of the last command buffer: %.2f ms. %@", viewport.gpuMs, viewport.device))
            Spacer(minLength: 0)
            let f = BuildFacts.shared
            HStack(spacing: 7) {
                Image(systemName: f.verified ? "checkmark.shield.fill" : "exclamationmark.shield").foregroundStyle(f.verified ? .green : .orange)
                Text("\(f.trap_sites) trap sites · \(f.unsafe_blocks) unsafe · SFI active").font(.system(size: 12, design: .monospaced))
            }
            .help("WebGPU core as compiled into this app: trap sites and unsafe blocks counted by the CleverLang compiler, \(f.laws_proven)/\(f.laws_total) laws proven. Guest code runs with software fault isolation.")
        }
        .padding(.horizontal, 16).padding(.vertical, 8)
        .background(.bar)
    }
}

struct Sidebar: View {
    let model: Model
    @ObservedObject var linux: LinuxMachine
    @ObservedObject var viewport: Viewport
    private var status: String {
        switch linux.phase {
        case .missing: "no kernel in this build"
        case .compiling: "compiling kernel…"
        case .ready: "ready to boot"
        case .booting: "booting…"
        case .running: "running"
        case .stopped(let why): why
        }
    }
    private var canBoot: Bool { if case .stopped = linux.phase { return true }; return linux.phase == .ready }
    private func time(_ v: Double?) -> String { v.map { String(format: "%.2f ms", $0) } ?? "" }
    private func action(_ title: String, _ icon: String, _ note: String, _ enabled: Bool, _ run: @escaping () -> Void) -> some View {
        Button(action: run) {
            HStack {
                Label(title, systemImage: icon)
                Spacer()
                Text(note).font(.system(size: 11, design: .monospaced)).foregroundStyle(.secondary)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain).disabled(!enabled).opacity(enabled ? 1 : 0.45)
    }
    var body: some View {
        List {
            Section("Sandboxes") {
                row(linux.preset.name, status, linux.phase == .running ? .green : .secondary)
                row("WebGPU demo", viewport.source == .demo ? "rendering" : "paused", viewport.source == .demo ? .green : .secondary)
            }
            Section("Machines") {
                ForEach(Preset.all) { p in
                    action(p.name, p.android != nil ? "iphone" : p.disk == nil ? "power" : "desktopcomputer", p.available ? p.detail : "no disk image",
                           p.available && linux.phase != .missing && (p != linux.preset || canBoot)) { model.start(p) }
                        .help(p.available ? "Start this machine. It replaces the one that runs." : p.missing)
                }
                if linux.preset.saved != nil {
                    action("Start from scratch", "arrow.clockwise", "", linux.phase == .running) { model.start(linux.preset, fresh: true) }
                        .help("Boot again instead of going on from the saved desktop, and save the new one")
                }
            }
            Section("Running machine") {
                action("Snapshot", "camera", time(linux.snapshotMs), linux.phase == .running) { linux.snapshot() }
                action("Restore", "arrow.counterclockwise", time(linux.restoreMs), linux.phase == .running && linux.hasSnapshot) { linux.restore() }
            }
            if linux.touch {
                Section("Phone") {
                    action("Back", "chevron.backward", "right click", linux.phase == .running) { linux.press(Phone.back) }
                    action("Home", "circle", "middle click", linux.phase == .running) { linux.press(Phone.home) }
                }
            }
            Section("Viewport") {
                action("WebGPU Metal Demo", viewport.source == .demo ? "pause.fill" : "play.fill", viewport.source == .demo ? String(format: "%.0f Hz", viewport.fps) : "", true) {
                    viewport.source = viewport.source == .demo ? .off : .demo
                }
                action(linux.touch ? "Phone screen" : linux.preset.disk == nil ? "Linux /dev/fb0" : "Linux desktop", "display", linux.mode.w > 0 ? "\(linux.mode.w)×\(linux.mode.h)" : "not open", linux.mode.w > 0) { viewport.source = .framebuffer }
            }
        }
        .listStyle(.sidebar)
    }
    private func row(_ name: String, _ text: String, _ tint: Color) -> some View {
        HStack(spacing: 8) {
            Circle().fill(tint).frame(width: 7, height: 7)
            VStack(alignment: .leading, spacing: 1) { Text(name); Text(text).font(.caption).foregroundStyle(.secondary) }
        }
        .accessibilityElement(children: .combine)
    }
}

struct Placeholder: View {
    @ObservedObject var linux: LinuxMachine
    let boot: () -> Void
    var body: some View {
        switch linux.phase {
        case .running, .booting: EmptyView()
        default:
            VStack(spacing: 10) {
                switch linux.phase {
                case .compiling: ProgressView().controlSize(.small); Text("Compiling the Linux kernel to ARM64")
                case .missing: Text("This build has no kernel. Set UNKERNEL_WASM and run tools/build_cleverbox.sh again.").multilineTextAlignment(.center)
                case .stopped(let why): Text("\(linux.preset.name): \(why)"); Button("Boot \(linux.preset.name)", action: boot)
                default: Button("Boot \(linux.preset.name)", action: boot).keyboardShortcut(.defaultAction)
                }
            }
            .padding(20).foregroundStyle(.white.opacity(0.85))
            .frame(maxWidth: .infinity, maxHeight: .infinity).background(Color(red: 0.043, green: 0.055, blue: 0.078))
        }
    }
}

struct ContentView: View {
    let model: Model
    private let metal: MetalView
    init(model: Model) { self.model = model; metal = MetalView(model.viewport, model.linux) }
    var body: some View {
        NavigationSplitView {
            Sidebar(model: model, linux: model.linux, viewport: model.viewport).navigationSplitViewColumnWidth(min: 240, ideal: 275, max: 340)
        } detail: {
            VStack(spacing: 0) {
                HUD(linux: model.linux, viewport: model.viewport)
                Divider()
                HSplitView {
                    Hosted(view: model.terminal).overlay { Placeholder(linux: model.linux) { model.boot() } }
                        .frame(minWidth: 320, maxWidth: .infinity, minHeight: 240, maxHeight: .infinity)
                    ZStack(alignment: .bottomLeading) {
                        Hosted(view: metal)
                        Caption(viewport: model.viewport)
                    }
                    .frame(minWidth: 320, maxWidth: .infinity, minHeight: 240, maxHeight: .infinity)
                }
            }
        }
        .navigationTitle("CleverBox")
    }
}

struct Caption: View {
    @ObservedObject var viewport: Viewport
    private var text: String {
        if !viewport.failure.isEmpty { return viewport.failure }
        switch viewport.source {
        case .off: return "Paused"
        case .demo: return "plasma.wgsl, driven from WebAssembly (\(viewport.guest))"
        case .framebuffer: return ""        // the guest's picture stays clean
        }
    }
    var body: some View {
        if !text.isEmpty {
            Text(text).font(.system(size: 11)).foregroundStyle(.white.opacity(0.85)).padding(.horizontal, 8).padding(.vertical, 4)
                .background(.black.opacity(0.45), in: RoundedRectangle(cornerRadius: 5)).padding(10)
        }
    }
}

// MARK: - Smoke test

/// Drives the real app once and reports measured numbers as JSON on stdout.
final class SmokeTest {
    let model: Model, shots: String?
    private var report: [String: Any] = [:], failed: [String] = []
    init(_ m: Model, _ s: String?) { model = m; shots = s }

    private func wait(_ what: String, _ seconds: Double, _ ok: @escaping @MainActor @Sendable () -> Bool) async {
        let end = Date().addingTimeInterval(seconds)
        while Date() < end { if await MainActor.run(body: ok) { return }; try? await Task.sleep(nanoseconds: 20_000_000) }
        log("\(what) failed; console:\n" + (await console()).trimmingCharacters(in: .newlines))
        failed.append(what)
    }
    private func type(_ s: String) async { await MainActor.run { model.linux.input(Array((s + "\r").utf8)) } }
    private func shot(_ name: String) async {
        guard let shots else { return }
        await MainActor.run {
            // A process may read its own windows without the Screen Recording permission. The call is
            // deprecated in favour of ScreenCaptureKit, which always needs it, so look it up by name.
            typealias Capture = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
            guard let w = NSApp.windows.first(where: { $0.isVisible }), let f = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"),
                  let image = unsafeBitCast(f, to: Capture.self)(.null, 8, UInt32(w.windowNumber), 1)?.takeRetainedValue() else { log("no screenshot"); return }
            try? NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: shots + "/" + name + ".png"))
        }
    }
    /// What the viewport draws, at its size, by its own code but into a texture: macOS shows and
    /// captures nothing of a window while the screen is locked.
    private func offscreen(_ name: String) async {
        guard let shots, let region = model.linux.shared, let gpu = cb_gpu_create(64 << 20) else { return }
        defer { cb_gpu_free(gpu) }
        let m = model.linux.mode, size = await MainActor.run { model.viewport.layer.frame.size }
        let w = max(1, Int(size.width) * 2), h = max(1, Int(size.height) * 2)
        ms_surface_size(cb_gpu_shim(gpu), UInt32(w), UInt32(h))
        guard let s = cb_screen_create(gpu, region + framebufferOffset, UInt64(framebufferBytes - framebufferOffset)) else { failed.append("offscreen viewport"); return }
        defer { cb_screen_free(s) }
        var px = [UInt8](repeating: 0, count: w * h * 4)
        guard cb_screen_draw(s, m.w, m.h, m.stride) == 0, ms_offscreen_read(cb_gpu_shim(gpu), &px) == 0,
              let data = CGDataProvider(data: Data(px) as CFData),
              let image = CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                                  bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue),
                                  provider: data, decode: nil, shouldInterpolate: false, intent: .defaultIntent) else { failed.append("offscreen viewport"); return }
        let lit = stride(from: 0, to: px.count, by: 404).filter { Int(px[$0]) + Int(px[$0 + 1]) + Int(px[$0 + 2]) > 60 }.count
        if lit * 404 < px.count / 5 { failed.append("a lit viewport") }
        try? NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: shots + "/" + name + ".png"))
    }
    private func visible() async -> Bool { await MainActor.run { NSApp.windows.contains { $0.occlusionState.contains(.visible) && $0.styleMask.contains(.titled) } } }
    private func console() async -> String { await MainActor.run { model.terminal.screen.text() } }

    private func finish() async -> Never {
        if !failed.isEmpty { log("console:\n" + (await console())) }
        report["failed"] = failed
        let d = try! JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys])
        print(String(decoding: d, as: UTF8.self))
        fflush(stdout)
        await MainActor.run { model.linux.shutdown() }
        exit(failed.isEmpty ? 0 : 1)
    }

    /// The Omarchy machine in the real window: started (or resumed), shown, and answering.
    func runOmarchy(fresh: Bool) async {
        let m = model.linux, v = model.viewport
        await MainActor.run { model.start(.omarchy, fresh: fresh) }
        await wait("running", 120) { m.phase == .running }
        if !(await MainActor.run { m.resumed }) { await wait("desktop", 300) { m.desktopMs != nil }; await wait("saved", 120) { m.hasSnapshot } }
        await wait("picture", 30) { v.source == .framebuffer && m.mode.w == 1280 }
        await type("uname -m; nproc")
        await wait("console", 20) { self.model.terminal.screen.text().contains("aarch64") }
        let frame = { m.shared!.load(fromByteOffset: 16, as: UInt64.self) }
        let before = frame()
        for x in stride(from: 4000, to: 28000, by: 1000) {
            await MainActor.run { m.event(2, 3, 0, x); m.event(2, 3, 1, 16000); m.event(2, 0, 0, 0) }
            try? await Task.sleep(nanoseconds: 30_000_000)
        }
        await wait("the pointer moves", 10) { frame() > before + 5 }
        try? await Task.sleep(nanoseconds: 2_000_000_000)
        await shot(fresh ? "omarchy" : "omarchy-resumed")
        let seen = await visible()
        await MainActor.run {
            if seen && v.fps < 30 { failed.append("frame rate") }
            m.sampleMemory()
            report = ["cpus": m.preset.cpus, "resumed": m.resumed, "console_ms": m.bootMs ?? -1, "desktop_ms": m.desktopMs ?? -1, "restore_ms": m.restoreMs ?? -1,
                      "viewport_fps": v.fps, "covered": !seen, "linux_rss_mib": m.rssMiB, "display_hz": NSScreen.main?.maximumFramesPerSecond ?? 0]
        }
        await finish()
    }

    @MainActor private static func viewport(_ v: NSView) -> MetalView? {
        if let m = v as? MetalView { return m }
        for s in v.subviews { if let m = viewport(s) { return m } }
        return nil
    }

    /// The phone in the real window: resumed, shown, and answering to a mouse in the viewport.
    func runAndroid(_ preset: Preset) async {
        let m = model.linux, v = model.viewport
        await MainActor.run { model.start(preset) }
        await wait("picture", 60) { m.pictureMs != nil && v.source == .framebuffer && m.mode.w == 1080 }
        let first = await MainActor.run { m.pictureMs ?? -1 }
        await type("uname -m; nproc; getprop ro.build.version.release")
        await wait("shell", 20) { let t = self.model.terminal.screen.text(); return t.contains("aarch64\n\(preset.cpus)\n17") }
        func pixels() -> [UInt32] {
            let p = (m.shared! + framebufferOffset).assumingMemoryBound(to: UInt32.self)
            return stride(from: 0, to: 1080 * 1920, by: 31).map { p[$0] }
        }
        @Sendable func differ(_ a: [UInt32], _ b: [UInt32]) -> Double { Double(zip(a, b).filter { $0 != $1 }.count) / Double(a.count) }
        func rest() async { try? await Task.sleep(nanoseconds: 2_500_000_000) }
        /// Mouse events of AppKit, at a place on the phone's screen.
        func mouse(_ kind: NSEvent.EventType, _ x: CGFloat, _ y: CGFloat) async {
            await MainActor.run {
                guard let w = NSApp.windows.first(where: { $0.isVisible }), let view = w.contentView.flatMap(Self.viewport) else { return }
                let b = view.bounds, k = min(b.width / 1080, b.height / 1920)
                let at = view.convert(NSPoint(x: b.midX + (x - 540) * k, y: b.midY + (960 - y) * k), to: nil)
                guard let e = NSEvent.mouseEvent(with: kind, location: at, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber,
                                                 context: nil, eventNumber: 0, clickCount: 1, pressure: 1) else { return }
                switch kind { case .leftMouseDown: view.mouseDown(with: e); case .leftMouseDragged: view.mouseDragged(with: e); default: view.mouseUp(with: e) }
            }
        }
        func swipe() async {
            await mouse(.leftMouseDown, 540, 1500)
            for i in 1...30 { try? await Task.sleep(nanoseconds: 8_000_000); await mouse(.leftMouseDragged, 540, 1500 - CGFloat(i) * 33) }
            await mouse(.leftMouseUp, 540, 510)
        }
        await rest()
        let home = pixels(), colours = Set(home).count
        if colours < 100 { failed.append("a lit home screen") }
        await shot("\(preset.id)-home")
        await swipe()
        await rest()
        let drawer = pixels()
        if differ(home, drawer) < 0.2 { failed.append("the swipe opens the app drawer") }
        await shot("\(preset.id)-drawer")
        await offscreen("\(preset.id)-viewport")
        await MainActor.run { m.snapshot() }
        await wait("snapshot", 20) { m.hasSnapshot && m.snapshotMs != nil }
        await mouse(.leftMouseDown, 412, 520); try? await Task.sleep(nanoseconds: 50_000_000); await mouse(.leftMouseUp, 412, 520)
        await rest(); await rest()
        let app = pixels()
        if differ(drawer, app) < 0.1 { failed.append("the tap opens an app") }
        await shot("\(preset.id)-app")
        await MainActor.run { m.pictureMs = nil; m.restore() }
        await wait("restored picture", 20) { m.pictureMs != nil }
        await rest()
        let again = pixels()
        if differ(drawer, again) > 0.02 { failed.append("Restore brings the drawer back") }
        // the Escape key, typed into the window, is Android's Back
        await MainActor.run {
            guard let w = NSApp.windows.first(where: { $0.isVisible }), let view = w.contentView.flatMap(Self.viewport) else { return }
            for kind in [NSEvent.EventType.keyDown, .keyUp] {
                guard let e = NSEvent.keyEvent(with: kind, location: .zero, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber, context: nil,
                                               characters: "\u{1b}", charactersIgnoringModifiers: "\u{1b}", isARepeat: false, keyCode: 53) else { return }
                if kind == .keyDown { view.keyDown(with: e) } else { view.keyUp(with: e) }
            }
        }
        await rest()
        if differ(home, pixels()) > 0.05 { failed.append("Escape closes the drawer") }
        let seen = await visible()
        await MainActor.run {
            if seen && v.fps < 30 { failed.append("frame rate") }
            m.sampleMemory()
            report = ["cpus": preset.cpus, "first_picture_ms": first, "restore_ms": m.restoreMs ?? -1, "restore_picture_ms": m.pictureMs ?? -1, "snapshot_ms": m.snapshotMs ?? -1,
                      "touch_ms": m.touchMs ?? -1, "home_colours": colours, "swipe_changed": differ(home, drawer), "tap_changed": differ(drawer, app),
                      "viewport_fps": v.fps, "covered": !seen, "rss_mib": m.rssMiB, "display_hz": NSScreen.main?.maximumFramesPerSecond ?? 0]
        }
        await finish()
    }

    func run() async {
        let m = model.linux, v = model.viewport
        await wait("demo frames", 10) { v.frames > 10 }
        await wait("kernel compile", 30) { m.phase == .ready }
        await MainActor.run { model.boot() }
        await wait("boot", 20) { m.phase == .running && m.hasSnapshot }
        await type("uname -a; echo before > /tmp/s")
        await wait("uname output", 5) { self.model.terminal.screen.text().contains("Linux") }
        await MainActor.run { m.snapshot() }
        await wait("snapshot", 5) { m.snapshotMs != nil }
        await type("echo after > /tmp/s; cat /tmp/s")
        await wait("guest change", 5) { self.model.terminal.screen.text().contains("\nafter") }
        await MainActor.run { m.restore() }
        await wait("restore", 5) { m.restoreMs != nil }
        await type("cat /tmp/s")
        await wait("restored state", 5) { let t = self.model.terminal.screen.text(); return t.contains("\nbefore") && !t.contains("\nafter") }
        let (f0, t0) = await MainActor.run { (v.frames, CACurrentMediaTime()) }
        var samples: [Double] = [], covered = 0
        for _ in 0..<10 {
            try? await Task.sleep(nanoseconds: 1_000_000_000)
            samples.append(await MainActor.run { v.fps })
            if await !visible() { covered += 1 }        // macOS shows no frames of a covered window
        }
        let hidden = covered
        let perSecond = samples.map { ($0 * 10).rounded() / 10 }
        let mean = await MainActor.run { Double(v.frames - f0) / (CACurrentMediaTime() - t0) }
        await shot("demo")
        let (fps, frames, gpu) = await MainActor.run { (v.fps, v.frames, v.gpuMs) }
        // a program that opens /dev/fb0 appears in the viewport
        await type("exec 3<>/dev/fb0; i=0; while [ $i -lt 480 ]; do printf \"$(printf '\\\\%03o\\\\%03o\\\\%03o\\\\000' $((i / 2)) $((255 - i / 2)) 160)%.0s\" $(seq 640); i=$((i + 1)); done >&3")
        await wait("framebuffer mode", 5) { v.source == .framebuffer }
        await wait("framebuffer pixels", 30) { m.shared.map { ($0 + framebufferOffset + 640 * 4 * 479).load(as: UInt32.self) != 0 } ?? false }   // last row drawn
        try? await Task.sleep(nanoseconds: 1_500_000_000)
        await shot("framebuffer")
        let fbFps = await MainActor.run { v.fps }, fbVisible = await visible()
        if hidden == 0 && mean < 30 { failed.append("demo frame rate") }
        if fbVisible && fbFps < 30 { failed.append("framebuffer frame rate") }
        await type("exec 3>&-")
        await wait("framebuffer released", 5) { v.source == .demo }
        await MainActor.run {
            m.sampleMemory()
            report = ["boot_ms": m.bootMs ?? -1, "kernel_compile_ms": m.compileMs ?? -1, "kernel_native": m.native, "snapshot_ms": m.snapshotMs ?? -1, "restore_ms": m.restoreMs ?? -1,
                      "linux_rss_mib": m.rssMiB, "demo_fps": fps, "demo_fps_samples": perSecond, "seconds_covered": hidden, "fb0_covered": !fbVisible, "demo_fps_mean_10s": mean, "viewport_px": "\(Int(v.layer.drawableSize.width))x\(Int(v.layer.drawableSize.height))", "demo_frames": frames, "demo_gpu_ms": gpu, "fb0_fps": fbFps, "gpu": v.device, "guest": v.guest,
                      "display_hz": NSScreen.main?.maximumFramesPerSecond ?? 0, "trap_sites": BuildFacts.shared.trap_sites, "unsafe_blocks": BuildFacts.shared.unsafe_blocks]
        }
        await finish()
    }
}

// MARK: - App

final class Delegate: NSObject, NSApplicationDelegate {
    let model = Model()
    var window: NSWindow!
    private var smoke: SmokeTest?

    func applicationDidFinishLaunching(_ n: Notification) {
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1440, height: 820), styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
                          backing: .buffered, defer: false)
        window.title = "CleverBox"
        window.contentViewController = NSHostingController(rootView: ContentView(model: model))
        window.setContentSize(NSSize(width: 1440, height: 820))
        window.contentMinSize = NSSize(width: 900, height: 480)
        window.isReleasedWhenClosed = false
        window.center()
        window.appearance = NSAppearance(named: .darkAqua)
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        model.start()
        let args = CommandLine.arguments
        if args.contains("--smoke-test") {
            window.level = .floating
            let t = SmokeTest(model, args.firstIndex(of: "--screenshot").flatMap { $0 + 1 < args.count ? args[$0 + 1] : nil })
            smoke = t
            let kind = args.firstIndex(of: "--smoke-test").flatMap { $0 + 1 < args.count ? args[$0 + 1] : nil }
            Task.detached { if let p = Preset.all.first(where: { $0.id == kind && $0.android != nil }) { await t.runAndroid(p) } else if let kind, kind.hasPrefix("omarchy") { await t.runOmarchy(fresh: kind == "omarchy") } else { await t.run() } }
        }
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ a: NSApplication) -> Bool { true }
    func applicationWillTerminate(_ n: Notification) { model.viewport.stop(); model.linux.shutdown() }
    @objc func boot() { model.start(.linux) }
    @objc func bootOmarchy() { model.start(.omarchy) }
    @objc func bootAndroid() { model.start(.android(4)) }
    @objc func snapshot() { model.linux.snapshot() }
    @objc func restore() { model.linux.restore() }
}

@main
enum CleverBox {
    static let delegate = Delegate()
    static func main() {
        let app = NSApplication.shared
        app.setActivationPolicy(.regular)
        app.delegate = delegate
        app.mainMenu = menu()
        app.run()
    }
    private static func menu() -> NSMenu {
        let bar = NSMenu()
        func add(_ title: String, _ items: [(String, Selector?, String)]) {
            let m = NSMenu(title: title), holder = NSMenuItem()
            for (t, s, k) in items { if t == "-" { m.addItem(.separator()) } else { m.addItem(withTitle: t, action: s, keyEquivalent: k) } }
            holder.submenu = m
            bar.addItem(holder)
        }
        add("CleverBox", [("About CleverBox", #selector(NSApplication.orderFrontStandardAboutPanel(_:)), ""), ("-", nil, ""),
                          ("Hide CleverBox", #selector(NSApplication.hide(_:)), "h"), ("Quit CleverBox", #selector(NSApplication.terminate(_:)), "q")])
        add("Edit", [("Copy", #selector(TerminalView.copy(_:)), "c"), ("Paste", #selector(TerminalView.paste(_:)), "v")])
        add("Sandbox", [("Boot Linux", #selector(Delegate.boot), "b"), ("Boot Omarchy ARM64 (SMP)", #selector(Delegate.bootOmarchy), "o"), ("Start Android 17 (wasmdroid SMP)", #selector(Delegate.bootAndroid), "a"), ("Snapshot", #selector(Delegate.snapshot), "s"), ("Restore", #selector(Delegate.restore), "r")])
        add("Window", [("Minimize", #selector(NSWindow.performMiniaturize(_:)), "m"), ("Close", #selector(NSWindow.performClose(_:)), "w"),
                       ("Enter Full Screen", #selector(NSWindow.toggleFullScreen(_:)), "f")])
        return bar
    }
}
