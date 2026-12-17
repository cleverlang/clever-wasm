// CleverBox: Linux, Omarchy and Android on cleverWASM, in as many workspaces as you like.
import AppKit
import SwiftUI

final class Delegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuItemValidation {
    let store = Store()
    var window: NSWindow!
    private var smoke: SmokeTest?

    func applicationDidFinishLaunching(_ n: Notification) {
        let room = NSScreen.main?.visibleFrame.size ?? NSSize(width: 1512, height: 944)
        let size = NSSize(width: min(1480, room.width - 40), height: min(940, room.height - 40))
        window = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView], backing: .buffered, defer: false)
        window.title = "CleverBox"
        window.titleVisibility = .hidden
        window.titlebarAppearsTransparent = true
        window.titlebarSeparatorStyle = .none
        window.backgroundColor = NSColor(srgbRed: 11 / 255, green: 13 / 255, blue: 17 / 255, alpha: 1)
        window.appearance = NSAppearance(named: .darkAqua)
        window.collectionBehavior = [.fullScreenPrimary]
        window.contentView = NSHostingView(rootView: ContentView(store: store))
        window.contentMinSize = NSSize(width: 980, height: 600)
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.setContentSize(size)
        window.center()
        if !CommandLine.arguments.contains("--smoke-test") { window.setFrameAutosaveName("CleverBox") }
        store.onPresent = { [weak self] on in self?.buttons(hidden: on) }
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        placeButtons()
        store.start()
        let args = CommandLine.arguments
        if let i = args.firstIndex(of: "--smoke-test") {
            window.level = .floating
            let shots = args.firstIndex(of: "--screenshot").flatMap { $0 + 1 < args.count ? args[$0 + 1] : nil }
            let kind = i + 1 < args.count && !args[i + 1].hasPrefix("-") ? args[i + 1] : "linux"
            let t = SmokeTest(store, window, shots)
            smoke = t
            Task { @MainActor in await t.run(kind) }
        }
    }

    // MARK: window

    private let lights: [NSWindow.ButtonType] = [.closeButton, .miniaturizeButton, .zoomButton]
    private func buttons(hidden: Bool) { for b in lights { window.standardWindowButton(b)?.isHidden = hidden && !window.styleMask.contains(.fullScreen) } }
    /// The bar is taller than a title bar: centre the window's buttons in it.
    private func placeButtons() {
        guard !window.styleMask.contains(.fullScreen), let bar = window.standardWindowButton(.closeButton)?.superview, let box = bar.superview else { return }
        let h = 52.0
        box.frame = NSRect(x: 0, y: window.frame.height - h, width: window.frame.width, height: h)
        bar.frame = box.bounds
        for (i, b) in lights.enumerated() {
            guard let v = window.standardWindowButton(b) else { continue }
            v.setFrameOrigin(NSPoint(x: 20 + Double(i) * 20, y: (h - v.frame.height) / 2))
        }
    }
    func windowDidResize(_ n: Notification) { placeButtons() }
    func windowDidExitFullScreen(_ n: Notification) { placeButtons(); buttons(hidden: store.presenting) }
    func windowDidBecomeKey(_ n: Notification) { placeButtons() }
    func windowDidResignKey(_ n: Notification) { placeButtons() }
    func windowDidChangeScreen(_ n: Notification) { placeButtons() }

    // MARK: quitting

    private var leaving = false
    func applicationShouldTerminateAfterLastWindowClosed(_ a: NSApplication) -> Bool { true }
    /// The machines are written to disk first, so that they go on at the next launch.
    func applicationShouldTerminate(_ a: NSApplication) -> NSApplication.TerminateReply {
        guard store.workspaces.contains(where: \.isLive), smoke == nil else { return .terminateNow }
        if leaving { return .terminateLater }
        leaving = true
        store.saveAll { a.reply(toApplicationShouldTerminate: true) }
        return .terminateLater
    }
    func applicationWillTerminate(_ n: Notification) { store.stopAll() }

    // MARK: menu

    @objc func newWorkspace() { store.presenting = false; store.launcher = true }
    @objc func toggleSidebar() { withAnimation(Theme.spring) { store.sidebar.toggle() } }
    @objc func present() { store.presenting.toggle() }
    @objc func nextPane() { store.nextPane() }
    @objc func pane(_ i: NSMenuItem) { store.pane = Pane.allCases[i.tag] }
    @objc func mode(_ i: NSMenuItem) { store.current?.setMode(Mode.allCases[i.tag]) }
    @objc func number(_ i: NSMenuItem) { store.select(number: i.tag) }
    @objc func next() { store.move(1) }
    @objc func previous() { store.move(-1) }
    @objc func startStop() { if let w = store.current { if w.phase == .paused { w.resume() } else if w.isLive { w.stop() } else { w.start() } } }
    @objc func pauseResume() { if let w = store.current { if w.phase == .paused { w.resume() } else { w.pause() } } }
    @objc func restart() { store.current?.restart() }
    @objc func snapshot() { store.current?.snapshot() }
    @objc func restore() { store.current?.restore() }
    @objc func rename() { store.presenting = false; store.sidebar = true; store.renaming = store.selection }
    @objc func cloneWorkspace() { store.current.map(store.clone) }
    @objc func deleteWorkspace() { store.deleting = store.current }
    @objc func capture() { store.metal.captured.toggle() }

    func validateMenuItem(_ i: NSMenuItem) -> Bool {
        let w = store.current, running = w?.phase == .running
        switch i.action {
        case #selector(toggleSidebar): i.title = store.sidebar ? "Hide Sidebar" : "Show Sidebar"; return !store.presenting
        case #selector(present): i.state = store.presenting ? .on : .off; return w != nil && !store.launcher
        case #selector(pane(_:)): i.state = Pane.allCases[i.tag] == store.pane ? .on : .off; return w != nil && !store.launcher
        case #selector(nextPane): return w != nil && !store.launcher
        case #selector(mode(_:)): i.state = w?.spec.mode == Mode.allCases[i.tag] ? .on : .off; return w.map { $0.missing(Mode.allCases[i.tag]) == nil && $0.activity == nil } ?? false
        case #selector(number(_:)):
            let known = store.workspaces.indices.contains(i.tag - 1)
            i.title = known ? store.workspaces[i.tag - 1].spec.name : "Workspace \(i.tag)"
            i.isHidden = !known
            i.state = known && store.workspaces[i.tag - 1].id == store.selection ? .on : .off
            return known
        case #selector(startStop): i.title = w?.phase == .paused ? "Resume" : w?.isLive == true ? "Save and Stop" : "Start"; return w != nil && w?.activity == nil
        case #selector(pauseResume): i.title = w?.phase == .paused ? "Resume" : "Pause"; return running || w?.phase == .paused
        case #selector(snapshot): return running
        case #selector(restore): return running && w?.hasSnapshot == true
        case #selector(capture): i.state = store.captured ? .on : .off; return running && store.metal.window != nil
        case #selector(restart), #selector(rename), #selector(cloneWorkspace), #selector(deleteWorkspace): return w != nil
        default: return true
        }
    }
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
        typealias Item = (String, Selector?, String, NSEvent.ModifierFlags, Int)
        func i(_ t: String, _ s: Selector?, _ k: String = "", _ m: NSEvent.ModifierFlags = .command, _ tag: Int = 0) -> Item { (t, s, k, m, tag) }
        let line = i("-", nil), bar = NSMenu()
        func add(_ title: String, _ items: [Item]) {
            let m = NSMenu(title: title), holder = NSMenuItem()
            for (t, s, k, f, tag) in items {
                if t == "-" { m.addItem(.separator()); continue }
                let item = m.addItem(withTitle: t, action: s, keyEquivalent: k)
                (item.keyEquivalentModifierMask, item.tag) = (f, tag)
            }
            holder.submenu = m
            bar.addItem(holder)
            if title == "Window" { NSApp.windowsMenu = m }
        }
        add("CleverBox", [i("About CleverBox", #selector(NSApplication.orderFrontStandardAboutPanel(_:))), line, i("Hide CleverBox", #selector(NSApplication.hide(_:)), "h"),
                          i("Hide Others", #selector(NSApplication.hideOtherApplications(_:)), "h", [.command, .option]), line, i("Quit CleverBox", #selector(NSApplication.terminate(_:)), "q")])
        add("File", [i("New Workspace", #selector(Delegate.newWorkspace), "n"), line, i("Close Window", #selector(NSWindow.performClose(_:)), "w")])
        add("Edit", [i("Undo", Selector(("undo:")), "z"), i("Redo", Selector(("redo:")), "z", [.command, .shift]), line, i("Cut", #selector(NSText.cut(_:)), "x"),
                     i("Copy", #selector(NSText.copy(_:)), "c"), i("Paste", #selector(NSText.paste(_:)), "v"), i("Select All", #selector(NSText.selectAll(_:)), "a")])
        add("View", Pane.allCases.enumerated().map { i($1.title, #selector(Delegate.pane(_:)), "", .command, $0) } + [i("Next View", #selector(Delegate.nextPane), "d"), line,
                     i("Hide Sidebar", #selector(Delegate.toggleSidebar), "\\"), i("Presentation Mode", #selector(Delegate.present), "h", [.command, .shift]),
                     i("Enter Full Screen", #selector(NSWindow.toggleFullScreen(_:)), "f", [.command, .control])])
        add("Workspace", [i("Start", #selector(Delegate.startStop), "r"), i("Pause", #selector(Delegate.pauseResume), "p", [.command, .option]), i("Restart from the Kernel", #selector(Delegate.restart), "r", [.command, .option]), line]
            + Mode.allCases.enumerated().map { i("Run with \($1.title)", #selector(Delegate.mode(_:)), String($0 + 1), [.command, .option], $0) }
            + [line, i("Snapshot", #selector(Delegate.snapshot), "s", [.command, .option]), i("Restore Snapshot", #selector(Delegate.restore), "z", [.command, .option]), line,
               i("Capture Keyboard", #selector(Delegate.capture), "k", [.command, .control]), line,
               i("Rename…", #selector(Delegate.rename)), i("Clone", #selector(Delegate.cloneWorkspace)), i("Delete…", #selector(Delegate.deleteWorkspace))])
        add("Window", [i("Minimize", #selector(NSWindow.performMiniaturize(_:)), "m"), i("Next Workspace", #selector(Delegate.next), "]", [.command, .shift]), i("Previous Workspace", #selector(Delegate.previous), "[", [.command, .shift]), line]
            + (1...9).map { i("Workspace \($0)", #selector(Delegate.number(_:)), String($0), .command, $0) })
        return bar
    }
}
