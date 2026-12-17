// Drives the real app, with the events of a real keyboard and mouse, and reports JSON on stdout.
//   CleverBox --smoke-test [linux|omarchy|android] [--screenshot DIR]
// Set CLEVERBOX_HOME to keep the user's own workspaces out of it.
import AppKit
import QuartzCore

@MainActor final class SmokeTest {
    let store: Store, window: NSWindow, shots: String?
    private var report: [String: Any] = [:], failed: [String] = []
    init(_ s: Store, _ w: NSWindow, _ shots: String?) { (store, window, self.shots) = (s, w, shots) }

    private func rest(_ seconds: Double) async { try? await Task.sleep(nanoseconds: UInt64(seconds * 1e9)) }
    @discardableResult private func wait(_ what: String, _ seconds: Double, _ ok: () -> Bool) async -> Bool {
        let end = Date().addingTimeInterval(seconds)
        while Date() < end { if ok() { return true }; await rest(0.02) }
        failed.append(what)
        log("smoke test: \(what) failed. \(store.current.map { "\($0.spec.name): \($0.phase) \($0.engine) \($0.activity ?? "")\n" + $0.terminal.screen.text().suffix(1500) } ?? "")")
        return false
    }
    private func expect(_ what: String, _ ok: Bool) { if !ok { failed.append(what); log("smoke test: \(what) failed") } }
    private func text(_ w: Workspace) -> String { w.terminal.screen.text() }
    private func type(_ w: Workspace, _ s: String) { w.input(Array((s + "\r").utf8)) }
    @discardableResult private func run(_ w: Workspace, _ cmd: String, _ seconds: Double = 60) async -> String {
        var answer: String?
        w.run(cmd) { _, s in answer = s }
        await wait("run: \(cmd)", seconds) { answer != nil }
        return answer ?? ""
    }
    private var seen: Bool { window.occlusionState.contains(.visible) }

    /// A process may read its own windows without the Screen Recording permission. The call is
    /// deprecated in favour of ScreenCaptureKit, which always needs it, so look it up by name.
    private func shot(_ name: String) {
        guard let shots else { return }
        typealias Capture = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
        guard let f = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"),
              let image = unsafeBitCast(f, to: Capture.self)(.null, 8, UInt32(window.windowNumber), 1)?.takeRetainedValue() else { log("no screenshot"); return }
        try? NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: shots + "/" + name + ".png"))
    }
    /// How many of a thumbnail's colours differ: a blank screen has one.
    private func colours(_ w: Workspace) -> Int {
        guard let d = w.region?.thumbnail(320)?.dataProvider?.data as Data? else { return 0 }
        return d.withUnsafeBytes { Set($0.bindMemory(to: UInt32.self)).count }
    }
    private func picture(_ w: Workspace) -> [UInt32] { (w.region?.thumbnail(320)?.dataProvider?.data as Data?).map { d in d.withUnsafeBytes { Array($0.bindMemory(to: UInt32.self)) } } ?? [] }
    private func differ(_ a: [UInt32], _ b: [UInt32]) -> Double { a.count == b.count && !a.isEmpty ? Double(zip(a, b).filter { $0 != $1 }.count) / Double(a.count) : 1 }

    // MARK: events

    private func key(_ code: UInt16, _ chars: String = "", _ flags: NSEvent.ModifierFlags = [], raw: UInt = 0) {
        let all = NSEvent.ModifierFlags(rawValue: flags.rawValue | raw)
        for kind in [NSEvent.EventType.keyDown, .keyUp] {
            guard let e = NSEvent.keyEvent(with: kind, location: .zero, modifierFlags: all, timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber, context: nil,
                                           characters: chars, charactersIgnoringModifiers: chars, isARepeat: false, keyCode: code) else { continue }
            NSApp.sendEvent(e)
        }
    }
    /// The right Command key held while another key is pressed: always the guest's.
    private func superKey(_ code: UInt16, _ chars: String) {
        let right = NSEvent.ModifierFlags(rawValue: NSEvent.ModifierFlags.command.rawValue | 0x10)
        for (flags, then) in [(right, true), (NSEvent.ModifierFlags(), false)] {
            if let e = NSEvent.keyEvent(with: .flagsChanged, location: .zero, modifierFlags: flags, timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber, context: nil,
                                        characters: "", charactersIgnoringModifiers: "", isARepeat: false, keyCode: 54) { NSApp.sendEvent(e) }
            if then { key(code, chars, .command, raw: 0x10) }
        }
    }
    private func mouse(_ kind: NSEvent.EventType, _ x: Double, _ y: Double) {       // from 0 to 1 on the guest's screen
        guard let s = store.current?.screen, s.h > 0 else { return }
        let b = store.metal.bounds, k = min(b.width / CGFloat(s.w), b.height / CGFloat(s.h))
        let at = store.metal.convert(NSPoint(x: b.midX + (x - 0.5) * CGFloat(s.w) * k, y: b.midY + (0.5 - y) * CGFloat(s.h) * k), to: nil)
        guard let e = NSEvent.mouseEvent(with: kind, location: at, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber,
                                         context: nil, eventNumber: 0, clickCount: 1, pressure: 1) else { return }
        switch kind {
        case .leftMouseDown: store.metal.mouseDown(with: e)
        case .leftMouseUp: store.metal.mouseUp(with: e)
        case .leftMouseDragged: store.metal.mouseDragged(with: e)
        default: store.metal.mouseMoved(with: e)
        }
    }

    // MARK: tests

    func run(_ kind: String) async {
        NSApp.activate(ignoringOtherApps: true)
        await rest(0.5)
        for w in store.workspaces { store.delete(w) }       // of an earlier run in the same CLEVERBOX_HOME
        await rest(0.3)
        shot("launcher")
        switch kind {
        case "omarchy": await omarchy()
        case "android": await android()
        default: await linux()
        }
        report["failed"] = failed
        report["covered"] = !seen       // macOS draws no frames for a covered window or a locked screen
        report["display_hz"] = NSScreen.main?.maximumFramesPerSecond ?? 0
        print(String(decoding: try! JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys]), as: UTF8.self))
        fflush(stdout)
        for w in store.workspaces { store.delete(w) }
        store.stopAll()
        exit(failed.isEmpty ? 0 : 1)
    }

    private func linux() async {
        let w = store.create(Spec(name: "Linux", guest: .linux, mode: .wasm, cpus: 2, memory: 512))
        await wait("boot", 60) { w.phase == .running && w.hasSnapshot }
        type(w, "uname -a; echo before > /tmp/s")
        await wait("uname", 10) { self.text(w).contains("Linux") && self.text(w).contains("aarch64") }
        expect("nproc", await run(w, "nproc").trimmingCharacters(in: .whitespacesAndNewlines) == "2")
        w.snapshot()
        await wait("snapshot", 10) { w.snapshotMs != nil }
        type(w, "echo after > /tmp/s; cat /tmp/s")
        await wait("a change", 10) { self.text(w).contains("\nafter") }
        w.restore()
        await wait("restore", 10) { w.restoreMs != nil }
        expect("the restored file", await run(w, "cat /tmp/s") == "before\n")
        report["linux_boot_ms"] = w.bootMs ?? -1
        report["linux_restore_ms"] = w.restoreMs ?? -1

        // the same machine in the other modes of its family: its file stays
        for m in [Mode.sfi, .aot, .wasm] where w.missing(m) == nil {
            w.setMode(m)
            await wait("move to \(m)", 60) { w.engine == m && w.phase == .running && w.switchMs != nil && w.activity == nil && w.restoreMs != nil }
            expect("the file in \(m)", await run(w, "cat /tmp/s") == "before\n")
            await wait("the audit in \(m)", 10) { w.execMaps != nil }
            if m == .aot { expect("no executable memory in AOT", w.execMaps == 0); shot("linux-aot") }
            report["switch_to_\(m)_ms"] = w.switchMs ?? -1
        }
        if w.missing(.hv) == nil {
            w.setMode(.hv)
            await wait("start in hv", 60) { w.engine == .hv && w.phase == .running && w.bootMs != nil }
            expect("the native kernel", await run(w, "uname -r").hasPrefix("7.3.9"))
            report["hv_boot_ms"] = w.bootMs ?? -1
            w.setMode(.wasm)
            await wait("back to wasm", 60) { w.engine == .wasm && w.phase == .running && w.activity == nil && w.restoreMs != nil }
            expect("the first session", await run(w, "cat /tmp/s") == "before\n")
        }

        // more workspaces at the same time
        store.clone(w)
        await wait("a clone", 60) { self.store.workspaces.count == 2 && self.store.current !== w && self.store.current?.phase == .running }
        if let c = store.current, c !== w {
            expect("the clone's name", c.spec.name == "Linux copy")
            expect("the clone's file", await run(c, "cat /tmp/s; echo clone > /tmp/s") == "before\n")
            expect("the original's file", await run(w, "cat /tmp/s") == "before\n")
        }
        let third = store.create(Spec(name: "Linux", guest: .linux, mode: .sfi, cpus: 4, memory: 256))
        await wait("a third workspace", 60) { third.phase == .running }
        expect("its name", third.spec.name == "Linux 2")
        expect("three machines at once", store.workspaces.filter { $0.phase == .running }.count == 3)
        key(18, "1", .command)
        await wait("⌘1", 5) { self.store.current === w }
        let was = store.pane
        key(2, "d", .command)
        await wait("⌘D", 5) { self.store.pane == Pane.allCases[(Pane.allCases.firstIndex(of: was)! + 1) % Pane.allCases.count] }
        key(42, "\\", .command)
        await wait("⌘\\", 5) { !self.store.sidebar }
        key(42, "\\", .command)

        // a program that opens /dev/fb0 appears on the screen
        store.pane = .split
        type(w, "exec 3<>/dev/fb0; i=0; while [ $i -lt 480 ]; do printf \"$(printf '\\\\%03o\\\\%03o\\\\%03o\\\\000' $((i / 2)) $((255 - i / 2)) 160)%.0s\" $(seq 640); i=$((i + 1)); done >&3")
        await wait("the framebuffer", 40) { w.screen.w > 0 && self.colours(w) > 50 }
        await rest(1.5)
        if seen { expect("the window shows it", store.canvas.drawn > 0) }
        await wait("the renderer", 10) { w.renderer != nil }
        expect("no GPU is claimed for it", w.renderer == "")
        shot("linux-split")
        store.suspendInactive = true
        expect("inactive workspaces stand still", store.workspaces.filter { $0.phase == .paused }.count == 2)
        store.suspendInactive = false
        expect("and go on", store.workspaces.allSatisfy { $0.phase == .running })
        store.delete(third)
        expect("delete", store.workspaces.count == 2 && !Files.exists(third.folder))
        w.stop()
        await wait("save and stop", 30) { w.phase == .off }
        w.start()
        await wait("start again", 30) { w.phase == .running && w.resumed }
        expect("the file after a stop", await run(w, "cat /tmp/s") == "before\n")
        type(w, "poweroff -f")
        await wait("a clean shutdown", 30) { w.phase == .off }
    }

    private func omarchy() async {
        let first: Mode = Files.missing(.omarchy, .hv) == nil ? .hv : .sfi
        let w = store.create(Spec(name: "Omarchy", guest: .omarchy, mode: first, cpus: 8, memory: 3072, fit: true))
        var order: [Mode] = [.hv, .sfi, .wasm, .aot].filter { w.missing($0) == nil }
        if let i = order.firstIndex(of: first) { order.remove(at: i); order.insert(first, at: 0) }
        for m in order {
            if m != w.spec.mode { w.setMode(m) }
            await wait("the desktop in \(m)", 600) { w.engine == m && w.phase == .running && w.desktopUp && w.activity == nil }
            await wait("a picture in \(m)", 60) { w.screen.w > 0 && self.colours(w) > 60 }
            expect("the CPUs in \(m)", await run(w, "nproc").trimmingCharacters(in: .whitespacesAndNewlines) == "8")
            let kernel = await run(w, "uname -sr").trimmingCharacters(in: .whitespacesAndNewlines)
            window.makeFirstResponder(store.metal)
            let desk = "/usr/lib/omarchy-vm/desk hyprctl clients | grep -c '^Window'"
            func windows() async -> Int { Int(await run(w, desk, 120).trimmingCharacters(in: .whitespacesAndNewlines)) ?? -1 }
            let count = await windows(), before = picture(w), t = CACurrentMediaTime()
            superKey(36, "\r")      // Super+Return: a new terminal
            var now = count
            while now <= count, CACurrentMediaTime() - t < 60 { await rest(0.05); now = await windows() }
            let took = CACurrentMediaTime() - t
            expect("a terminal opens in \(m): \(count) windows, then \(now)", now == count + 1)
            await wait("its picture in \(m)", 60) { self.differ(before, self.picture(w)) > 0.1 }
            await rest(m == .aot ? 12 : m == .hv ? 1.5 : 5)
            if store.metal.bounds.width * (window.backingScaleFactor) <= 3840 { expect("one guest pixel for each of the display in \(m)", w.screen.w == Int(store.metal.bounds.width * window.backingScaleFactor) & ~1) }
            for i in 0...30 { mouse(.mouseMoved, 0.2 + Double(i) * 0.02, 0.4); await rest(0.02) }
            let frames = w.region?.frame ?? 0
            for i in 0...30 { mouse(.mouseMoved, 0.8 - Double(i) * 0.02, 0.6); await rest(0.03) }
            await wait("the pointer moves in \(m)", 30) { (w.region?.frame ?? 0) > frames + 3 }
            await wait("the audit in \(m)", 20) { w.execMaps != nil }
            if m == .aot { expect("no executable memory in AOT", w.execMaps == 0) }
            let gpu = Graphics(w: w)
            expect("Metal draws for the guest in \(m)", gpu.metal && w.renderer!.contains("ANGLE Metal Renderer"))
            let gl = await run(w, "/usr/lib/omarchy-vm/desk eglinfo -B | grep -m1 'profile renderer'", 240).trimmingCharacters(in: .whitespacesAndNewlines)
            expect("the guest's OpenGL in \(m)", gl.contains("virgl") && !gl.contains("llvmpipe"))
            expect("the kernel's GPU driver in \(m)", await run(w, "dmesg | grep -c '+virgl'").trimmingCharacters(in: .whitespacesAndNewlines) == "1")
            await run(w, "/usr/lib/omarchy-vm/desk sh -c 'setsid eglgears_wayland >/dev/null 2>&1 </dev/null &'")
            await rest(m == .aot ? 10 : 4)
            let from = (frames: w.region?.frame ?? 0, drawn: store.canvas.drawn, at: CACurrentMediaTime())
            await rest(5)
            let seconds = CACurrentMediaTime() - from.at, guestFps = Double((w.region?.frame ?? 0) - from.frames) / seconds, windowFps = Double(store.canvas.drawn - from.drawn) / seconds
            expect("the guest's frame rate in \(m)", guestFps > 30)
            expect("the frame rate on the bar in \(m)", abs(w.fps - guestFps) < 0.35 * guestFps)
            if seen { expect("the window's frame rate in \(m)", windowFps > 30) }
            shot("omarchy-\(m)-gears")
            await run(w, "pkill eglgears")
            report["omarchy_\(m)"] = ["kernel": kernel, "boot_ms": w.bootMs ?? -1, "desktop_ms": w.desktopMs ?? -1, "restore_ms": w.restoreMs ?? -1, "switch_ms": w.switchMs ?? -1, "terminal_s": took,
                                      "guest_fps": guestFps, "window_fps": windowFps, "renderer": w.renderer ?? "", "guest_gl": gl, "screen": "\(w.screen.w)x\(w.screen.h)", "rss_mib": w.rss, "exec_maps": w.execMaps ?? -1, "colours": colours(w)]
            shot("omarchy-\(m)")
        }
        if w.missing(.hv) == nil {
            w.setMode(.hv)
            await wait("hv goes on", 60) { w.engine == .hv && w.phase == .running && w.resumed && w.activity == nil && w.screen.w > 0 }
            await rest(1)
        }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString("echo pasted-from-the-mac", forType: .string)
        window.makeFirstResponder(store.metal)
        let before = picture(w)
        key(9, "v", .command, raw: 0x8)
        await wait("⌘V types into the guest", 60) { self.differ(before, self.picture(w)) > 0.002 }
        await rest(1)
        key(36, "\r")
        await rest(1)
        shot("omarchy-paste")
        expect("the guest's clipboard", await run(w, "/usr/lib/omarchy-vm/desk wl-paste -n").contains("pasted-from-the-mac"))
        w.spec.fit = false
        w.spec.resolution = Resolution(w: 1512, h: 982)
        w.applyResolution()
        await wait("another resolution", 60) { w.screen.w == 1512 && w.screen.h == 982 }
        await rest(2)
        store.pane = .split
        await rest(1.5)
        shot("omarchy-split")
        store.pane = .desktop
        store.presenting = true
        w.spec.fit = true
        w.applyResolution()
        await rest(2)
        shot("omarchy-presentation")
        store.presenting = false
    }

    private func android() async {
        let w = store.create(Spec(name: "Android", guest: .android, mode: .wasm, cpus: 4, memory: 2048))
        await wait("a picture", 90) { w.pictureMs != nil && w.screen.w == 1080 }
        report["android_picture_ms"] = w.pictureMs ?? -1
        expect("Android 17", await run(w, "getprop ro.build.version.release") == "17\n")
        await rest(3)
        let home = picture(w)
        expect("a lit home screen", colours(w) > 100)
        shot("android-home")
        mouse(.leftMouseDown, 0.5, 0.78)
        for i in 1...30 { await rest(0.008); mouse(.leftMouseDragged, 0.5, 0.78 - Double(i) * 0.017) }
        mouse(.leftMouseUp, 0.5, 0.27)
        await rest(3)
        expect("a swipe opens the app drawer", differ(home, picture(w)) > 0.2)
        shot("android-drawer")
        window.makeFirstResponder(store.metal)
        key(53, "\u{1b}")
        await rest(3)
        expect("Escape closes it", differ(home, picture(w)) < 0.05)
        expect("Metal draws for Android", Graphics(w: w).metal)
    }
}
