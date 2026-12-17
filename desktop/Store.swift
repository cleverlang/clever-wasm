// All workspaces, what the window shows of them, and where they are kept.
import AppKit
import Combine
import SwiftUI

/// Facts about the build, written by tools/build_cleverbox.sh from compiler output.
struct BuildFacts: Decodable {
    var trap_sites = -1, unsafe_blocks = -1, laws_proven = 0, laws_total = 0
    static let shared: BuildFacts = Bundle.main.url(forResource: "build", withExtension: "json")
        .flatMap { try? Data(contentsOf: $0) }.flatMap { try? JSONDecoder().decode(BuildFacts.self, from: $0) } ?? BuildFacts()
    var verified: Bool { trap_sites == 0 && unsafe_blocks == 0 }
}

enum Pane: String, CaseIterable {
    case desktop, split, terminal
    var title: String { switch self { case .desktop: "Desktop"; case .split: "Split"; case .terminal: "Terminal" } }
    var icon: String { switch self { case .desktop: "display"; case .split: "rectangle.split.1x2"; case .terminal: "terminal" } }
}

final class Store: ObservableObject {
    @Published private(set) var workspaces: [Workspace] = []
    @Published private(set) var selection: UUID?
    @Published var pane = Pane.desktop { didSet { if pane != oldValue { show() } } }
    @Published var sidebar = true
    @Published var presenting = false { didSet { onPresent?(presenting); if presenting, pane == .terminal { pane = .desktop }; focus() } }
    @Published var launcher = false { didSet { show() } }
    @Published var renaming: UUID?
    @Published var deleting: Workspace?
    @Published var captured = false
    @Published var suspendInactive: Bool { didSet { UserDefaults.standard.set(suspendInactive, forKey: "suspendInactive"); settle() } }
    let canvas = Viewport()
    let metal: MetalView
    var onPresent: ((Bool) -> Void)?
    private var timer: Timer?, saves: DispatchWorkItem?, asleep: Set<UUID> = []
    private var index: URL { Files.home.appendingPathComponent("workspaces.json") }
    private struct Saved: Codable { var selection: UUID?, workspaces: [Spec] }

    var current: Workspace? { workspaces.first { $0.id == selection } }

    init() {
        metal = MetalView(canvas)
        suspendInactive = UserDefaults.standard.bool(forKey: "suspendInactive")
        metal.onCapture = { [weak self] on in DispatchQueue.main.async { self?.captured = on } }
        let saved = (try? Data(contentsOf: index)).flatMap { try? JSONDecoder().decode(Saved.self, from: $0) }
        workspaces = (saved?.workspaces ?? []).map(make)
        selection = saved?.selection ?? workspaces.first?.id
        launcher = workspaces.isEmpty
    }

    /// Open the window's content. Machines that ran when the app was quit go on.
    func start() {
        canvas.start()
        for w in workspaces where w.spec.wasRunning && (w.id == selection || !suspendInactive) { w.start() }
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in self?.workspaces.forEach { $0.sample() } }
        show()
    }

    private func make(_ s: Spec) -> Workspace {
        let w = Workspace(s)
        w.changed = { [weak self] in self?.persist() }
        w.pictureChanged = { [weak self, weak w] in
            guard let self, let w, w.id == self.selection else { return }
            if w.isLive { self.canvas.show(w.region) }
            self.metal.window?.invalidateCursorRects(for: self.metal)
        }
        return w
    }

    private func persist() {
        saves?.cancel()
        let work = DispatchWorkItem { [weak self] in self?.write() }
        saves = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3, execute: work)
    }
    private func write() {
        try? FileManager.default.createDirectory(at: Files.home, withIntermediateDirectories: true)
        let e = JSONEncoder()
        e.outputFormatting = [.prettyPrinted, .sortedKeys]
        if let d = try? e.encode(Saved(selection: selection, workspaces: workspaces.map(\.spec))) { try? d.write(to: index, options: .atomic) }
    }

    // MARK: workspaces

    func freeName(_ base: String) -> String {
        let names = Set(workspaces.map(\.spec.name))
        return names.contains(base) ? (2...).lazy.map { "\(base) \($0)" }.first { !names.contains($0) }! : base
    }
    @discardableResult func create(_ s: Spec) -> Workspace {
        var s = s
        s.name = freeName(s.name)
        let w = make(s)
        withAnimation(Theme.spring) { workspaces.append(w) }
        launcher = false
        select(w)
        if s.guest == .linux, pane != .terminal { pane = .terminal }
        if s.guest != .linux, pane != .desktop { pane = .desktop }
        w.start()
        persist()
        return w
    }
    func select(_ w: Workspace) {
        launcher = false
        if selection != w.id {
            selection = w.id
            if pane == .desktop, w.spec.guest == .linux { pane = .terminal }
            if pane == .terminal, w.spec.guest != .linux { pane = .desktop }
        }
        settle()
        show()
        persist()
    }
    func select(number n: Int) { if workspaces.indices.contains(n - 1) { select(workspaces[n - 1]) } }
    func move(_ by: Int) {
        guard let i = workspaces.firstIndex(where: { $0.id == selection }), !workspaces.isEmpty else { return }
        select(workspaces[(i + by + workspaces.count) % workspaces.count])
    }
    /// With "suspend inactive": only the selected machine runs.
    private func settle() {
        for w in workspaces {
            if w.id == selection || !suspendInactive { if asleep.remove(w.id) != nil { w.resume() } }
            else if w.phase == .running { w.pause(); if w.phase == .paused { asleep.insert(w.id) } }
        }
    }
    func clone(_ w: Workspace) {
        var s = w.spec
        s.id = UUID()
        s.name = freeName(w.spec.name + " copy")
        s.wasRunning = false
        let copy = make(s)
        // A clone of the files shares their blocks on APFS. A machine that runs is saved into the copy as it is now.
        try? FileManager.default.createDirectory(at: copy.folder.deletingLastPathComponent(), withIntermediateDirectories: true)
        if Files.exists(w.folder) { try? FileManager.default.copyItem(at: w.folder, to: copy.folder) }
        copy.preview = w.preview
        withAnimation(Theme.spring) { workspaces.insert(copy, at: (workspaces.firstIndex { $0 === w } ?? workspaces.count - 1) + 1) }
        persist()
        guard w.phase == .running, w.canSave else { select(copy); return }
        try? FileManager.default.createDirectory(at: copy.folder, withIntermediateDirectories: true)
        let file = copy.state(w.engine)
        try? FileManager.default.removeItem(at: file)
        w.export(to: file) { [weak self, weak copy] ok in
            guard let self, let copy, self.workspaces.contains(where: { $0 === copy }) else { return }
            self.select(copy)
            if ok { copy.start() }
        }
    }
    func delete(_ w: Workspace) {
        w.discard()
        try? FileManager.default.removeItem(at: w.folder)
        let i = workspaces.firstIndex { $0 === w } ?? 0
        withAnimation(Theme.spring) { workspaces.removeAll { $0 === w } }
        if selection == w.id {
            selection = nil
            if workspaces.isEmpty { launcher = true } else { select(workspaces[min(i, workspaces.count - 1)]) }
        }
        persist()
    }

    /// Save every machine that runs, then call back. For quitting.
    func saveAll(_ done: @escaping () -> Void) {
        let live = workspaces.filter(\.isLive)
        for w in workspaces { w.spec.wasRunning = w.isLive }
        saves?.cancel()
        write()
        var left = live.count
        if left == 0 { done(); return }
        for w in live { w.stop { left -= 1; if left == 0 { done() } } }
    }
    func stopAll() {
        canvas.stop()
        workspaces.forEach { $0.shutdown() }
    }

    // MARK: view

    /// Draw what can be seen and nothing else.
    private func show() {
        let w = launcher ? nil : current
        metal.workspace = w
        if let w { canvas.show(w.region) }
        canvas.show(w != nil && pane != .terminal)
        focus()
    }
    func focus() {
        DispatchQueue.main.async { [self] in
            guard let window = metal.window ?? current?.terminal.window, renaming == nil, !launcher else { return }
            if pane == .terminal { window.makeFirstResponder(current?.terminal) } else if metal.window != nil { window.makeFirstResponder(metal) }
            metal.resized()
        }
    }
    func nextPane() {
        let all = Pane.allCases
        pane = all[(all.firstIndex(of: pane)! + 1) % all.count]
    }
}
