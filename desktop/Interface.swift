// The window's content.
import AppKit
import SwiftUI

func milliseconds(_ v: Double?) -> String {
    guard let v else { return "–" }
    return v < 10 ? String(format: "%.2f ms", v) : v < 1000 ? String(format: "%.0f ms", v) : String(format: "%.1f s", v / 1000)
}

extension Workspace {
    var status: String {
        if let activity { return activity }
        switch phase {
        case .off: return Files.exists(state(spec.mode)) ? "Saved" : "Stopped"
        case .compiling: return "Compiling"
        case .booting: return resumed ? "Restoring" : "Booting"
        case .running: return spec.guest == .omarchy && !desktopUp ? "Starting the desktop" : "Running"
        case .paused: return "Paused"
        case .failed: return "Failed"
        }
    }
    var light: Color {
        if activity != nil { return Theme.warn }
        switch phase {
        case .off: return Theme.faint
        case .compiling, .booting: return Theme.warn
        case .running: return spec.guest == .omarchy && !desktopUp ? Theme.warn : Theme.good
        case .paused: return Theme.accent
        case .failed: return Theme.bad
        }
    }
    var working: Bool { activity != nil || [.compiling, .booting, .running].contains(phase) }
    var shape: String { "\(spec.cpus) CPU · " + (spec.memory >= 1024 ? String(format: "%g GiB", (Double(spec.memory) / 102.4).rounded() / 10) : "\(spec.memory) MiB") }
    func uptime(_ now: Date) -> String {
        guard let started else { return "" }
        let s = max(0, Int(now.timeIntervalSince(started)))
        return s < 3600 ? String(format: "%d:%02d", s / 60, s % 60) : String(format: "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60)
    }
}

// MARK: - Sidebar

struct WorkspaceCard: View {
    @ObservedObject var w: Workspace
    @ObservedObject var store: Store
    let number: Int
    @State private var over = false
    @State private var name = ""
    @FocusState private var editing: Bool
    private var on: Bool { store.selection == w.id && !store.launcher }

    var body: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack(alignment: .top, spacing: 10) {
                thumbnail
                VStack(alignment: .leading, spacing: 4) {
                    if store.renaming == w.id {
                        TextField("Name", text: $name).textFieldStyle(.plain).font(Theme.ui(13, .semibold)).focused($editing)
                            .onAppear { name = w.spec.name; DispatchQueue.main.async { editing = true } }
                            .onSubmit { rename() }.onExitCommand { store.renaming = nil; store.focus() }
                    } else { Text(w.spec.name).font(Theme.ui(13, .semibold)).foregroundStyle(Theme.text).lineLimit(1) }
                    HStack(spacing: 6) {
                        Pulse(color: w.light, active: w.working && w.phase != .paused)
                        Text(w.status).font(Theme.ui(11)).foregroundStyle(Theme.dim).lineLimit(1)
                    }
                    HStack(spacing: 6) {
                        ModePill(mode: w.spec.mode)
                        Text(w.shape).font(Theme.mono(10)).foregroundStyle(Theme.faint).lineLimit(1)
                    }
                }
                Spacer(minLength: 0)
            }
            if on || over {
                HStack(spacing: 2) {
                    TimelineView(.periodic(from: .now, by: 1)) { t in
                        Text(w.started != nil ? "up \(w.uptime(t.date))" : w.phase == .off && number < 10 ? "⌘\(number)" : "").font(Theme.mono(10)).foregroundStyle(Theme.faint)
                    }
                    Spacer()
                    IconButton(icon: "camera", help: "Snapshot this workspace", size: 22, enabled: w.phase == .running) { w.snapshot() }
                    IconButton(icon: "arrow.counterclockwise", help: "Restore its last snapshot", size: 22, enabled: w.phase == .running && w.hasSnapshot) { w.restore() }
                    if w.phase == .paused { IconButton(icon: "play.fill", help: "Resume", size: 22) { w.resume() } }
                    else if w.isLive { IconButton(icon: "stop.fill", help: w.canSave ? "Save and stop" : "Stop", size: 22, enabled: w.activity == nil) { w.stop() } }
                    else { IconButton(icon: "play.fill", help: "Start", size: 22) { store.select(w); w.start() } }
                    Menu { WorkspaceMenu(w: w, store: store) } label: { Image(systemName: "ellipsis").font(.system(size: 11, weight: .semibold)).foregroundStyle(Theme.dim).frame(width: 22, height: 22) }
                        .menuStyle(.button).buttonStyle(.plain).menuIndicator(.hidden).fixedSize().accessibilityLabel("More")
                }
            }
        }
        .padding(10)
        .card(12, fill: on ? Color.white.opacity(0.09) : over ? Theme.fill : .clear, stroke: on ? w.spec.mode.tint.opacity(0.35) : over ? Theme.hairline : .clear)
        .contentShape(Rectangle())
        .onTapGesture { store.select(w) }
        .onHover { over = $0 }
        .contextMenu { WorkspaceMenu(w: w, store: store) }
        .accessibilityElement(children: .contain).accessibilityLabel("Workspace \(w.spec.name), \(w.status), \(w.spec.mode.title)")
    }
    private func rename() {
        let n = name.trimmingCharacters(in: .whitespacesAndNewlines)
        if !n.isEmpty { w.spec.name = n }
        store.renaming = nil
        store.focus()
    }
    private var thumbnail: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 7, style: .continuous).fill(Theme.high)
            if w.spec.guest != .linux, let p = w.preview { Image(decorative: p, scale: 2).resizable().aspectRatio(contentMode: .fill).frame(width: 74, height: 50).opacity(w.isLive ? 1 : 0.45) }
            else { Image(systemName: w.spec.guest.icon).font(.system(size: 17, weight: .medium)).foregroundStyle(w.spec.mode.tint.opacity(0.85)) }
        }
        .frame(width: 74, height: 50).clipShape(RoundedRectangle(cornerRadius: 7, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 7, style: .continuous).strokeBorder(Theme.hairline))
    }
}

struct WorkspaceMenu: View {
    @ObservedObject var w: Workspace
    let store: Store
    var body: some View {
        if w.isLive {
            if w.phase == .paused { Button("Resume") { w.resume() } } else { Button("Pause") { w.pause() }.disabled(w.phase != .running) }
            if w.canSave { Button("Save and Stop") { w.stop() }.disabled(w.activity != nil) }
            Button("Restart from the Kernel") { store.select(w); w.restart() }
            Button("Turn Off without Saving") { w.discard() }
        } else {
            Button("Start") { store.select(w); w.start() }
            Button("Start from the Kernel") { store.select(w); w.start(fresh: true) }
        }
        Divider()
        Button("Snapshot") { w.snapshot() }.disabled(w.phase != .running)
        Button("Restore Snapshot") { w.restore() }.disabled(w.phase != .running || !w.hasSnapshot)
        Menu("Display") {
            ForEach(Resolution.all, id: \.self) { r in
                Toggle(r.label, isOn: Binding(get: { !w.spec.fit && w.spec.resolution == r }, set: { _ in w.spec.fit = false; w.spec.resolution = r; w.applyResolution() }))
            }
            Toggle("Match the Window (Retina)", isOn: Binding(get: { w.spec.fit }, set: { w.spec.fit = $0; w.applyResolution() }))
        }
        .disabled(w.spec.guest != .omarchy)
        Divider()
        Button("Rename…") { store.sidebar = true; store.presenting = false; store.renaming = w.id }
        Button("Clone") { store.clone(w) }
        Button("Delete…", role: .destructive) { store.deleting = w }
    }
}

struct Sidebar: View {
    @ObservedObject var store: Store
    @State private var over = false
    var body: some View {
        VStack(spacing: 0) {
            HStack {
                Spacer()
                IconButton(icon: "sidebar.left", help: "Hide the sidebar (⌘\\)") { withAnimation(Theme.spring) { store.sidebar = false } }
            }
            .frame(height: 52).padding(.horizontal, 12).background(WindowDrag())
            HStack {
                Text("Workspaces").font(Theme.ui(11, .semibold)).foregroundStyle(Theme.faint)
                Spacer()
                Text("\(store.workspaces.count)").font(Theme.mono(10)).foregroundStyle(Theme.faint)
            }
            .padding(.horizontal, 20).padding(.bottom, 8)
            ScrollView {
                LazyVStack(spacing: 4) {
                    ForEach(Array(store.workspaces.enumerated()), id: \.element.id) { i, w in WorkspaceCard(w: w, store: store, number: i + 1) }
                }
                .padding(.horizontal, 10)
            }
            .scrollIndicators(.never)
            Spacer(minLength: 0)
            Button { store.launcher = true } label: {
                HStack(spacing: 8) {
                    Image(systemName: "plus").font(.system(size: 11, weight: .bold))
                    Text("New Workspace").font(Theme.ui(13, .medium))
                    Spacer()
                    Text("⌘N").font(Theme.mono(11)).foregroundStyle(Theme.faint)
                }
                .foregroundStyle(Theme.text).padding(.horizontal, 12).frame(height: 36).card(10, fill: over ? Theme.hover : Theme.fill).contentShape(Rectangle())
            }
            .buttonStyle(.plain).onHover { over = $0 }.padding(.horizontal, 10).padding(.top, 10)
            Toggle(isOn: $store.suspendInactive) { Text("Suspend inactive workspaces").font(Theme.ui(11)).foregroundStyle(Theme.dim) }
                .toggleStyle(.switch).controlSize(.mini).frame(maxWidth: .infinity, alignment: .leading).padding(.horizontal, 20).padding(.vertical, 12)
                .help("Only the workspace in front uses the processor. The others stand still and go on when you select them.")
        }
        .frame(width: 272).background(Glass())
        .overlay(alignment: .trailing) { Hairline(vertical: true) }
    }
}

// MARK: - Top bar

struct ModeCard: View {
    @ObservedObject var w: Workspace
    let mode: Mode, go: () -> Void
    private var note: String {
        if let why = w.missing(mode) { return why }
        if mode == w.spec.mode { return "This workspace runs in this mode." }
        if !w.canSave || !w.isLive { return w.isLive ? "The workspace starts again in this mode." : "The workspace will start in this mode." }
        if mode.family == w.engine.family { return "The running machine moves over with its windows and programs, usually in a second or two." }
        return "Another kernel, so another session: this one is saved, and the \(mode.title) session \(Files.exists(w.state(mode)) ? "goes on where it was" : "starts")."
    }
    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 9) {
                Image(systemName: mode.icon).font(.system(size: 15, weight: .semibold)).foregroundStyle(mode.tint)
                    .frame(width: 32, height: 32).background(mode.tint.opacity(0.14), in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                VStack(alignment: .leading, spacing: 1) {
                    Text(mode.title).font(Theme.ui(14, .semibold)).foregroundStyle(Theme.text)
                    Text(mode.tag).font(Theme.mono(11)).foregroundStyle(mode.tint)
                }
            }
            Text(mode.detail).font(Theme.ui(12)).foregroundStyle(Theme.dim).fixedSize(horizontal: false, vertical: true)
            Hairline()
            Text(note).font(Theme.ui(12)).foregroundStyle(w.missing(mode) == nil ? Theme.text : Theme.warn).fixedSize(horizontal: false, vertical: true)
            if mode != w.spec.mode, w.missing(mode) == nil {
                Button("Switch to \(mode.title)", action: go).buttonStyle(FilledButton(tint: mode.tint)).keyboardShortcut(.defaultAction).disabled(w.activity != nil)
            }
        }
        .padding(16).frame(width: 320)
    }
}

struct ModeSwitcher: View {
    @ObservedObject var w: Workspace
    let compact: Bool
    @State private var asked: Mode?
    var body: some View {
        Segments(items: Mode.allCases, selection: w.spec.mode, tint: { $0.tint }, help: { "\($0.title): \($0.tag)" }, pick: { asked = $0 }) { m in
            HStack(spacing: 5) {
                Image(systemName: m.icon).font(.system(size: 10, weight: .semibold))
                if !compact { Text(m.title).font(Theme.ui(12, .medium)) } else { Text(m.short).font(Theme.mono(11, .semibold)) }
            }
            .opacity(w.missing(m) == nil ? 1 : 0.5)
        }
        .popover(item: $asked, arrowEdge: .bottom) { m in ModeCard(w: w, mode: m) { asked = nil; w.setMode(m) }.background(Theme.raised) }
    }
}

struct TopBar: View {
    @ObservedObject var store: Store
    @ObservedObject var w: Workspace
    private func row(_ compact: Bool) -> some View {
        HStack(spacing: 12) {
            if !store.sidebar { IconButton(icon: "sidebar.left", help: "Show the sidebar (⌘\\)") { withAnimation(Theme.spring) { store.sidebar = true } }.padding(.leading, 68) }
            VStack(alignment: .leading, spacing: 1) {
                Text(w.spec.name).font(Theme.ui(13, .semibold)).foregroundStyle(Theme.text).lineLimit(1)
                Text(w.status).font(Theme.ui(11)).foregroundStyle(Theme.dim).lineLimit(1)
            }
            .frame(minWidth: 110, maxWidth: 260, alignment: .leading).allowsHitTesting(false)
            Spacer(minLength: 4)
            ModeSwitcher(w: w, compact: compact)
            Spacer(minLength: 4)
            Segments(items: Pane.allCases, selection: store.pane, help: { "\($0.title) (⌘D for the next view)" }, pick: { store.pane = $0 }) { p in
                HStack(spacing: 5) { Image(systemName: p.icon).font(.system(size: 11, weight: .medium)); if !compact { Text(p.title).font(Theme.ui(12, .medium)) } }
            }
            HStack(spacing: 0) {
                IconButton(icon: "camera", help: "Snapshot", enabled: w.phase == .running) { w.snapshot() }
                IconButton(icon: "arrow.counterclockwise", help: "Restore the last snapshot", enabled: w.phase == .running && w.hasSnapshot) { w.restore() }
                IconButton(icon: "rectangle.inset.filled", help: "Presentation mode (⌘⇧H)") { store.presenting = true }
            }
        }
        .padding(.horizontal, 14)
    }
    var body: some View {
        ViewThatFits(in: .horizontal) { row(false); row(true) }.frame(height: 52).frame(maxWidth: .infinity)
            .background(WindowDrag()).background(Theme.base).overlay(alignment: .bottom) { Hairline() }
    }
}

// MARK: - Telemetry

struct Gauge: View {
    let name: String, value: String
    var tint = Theme.text, icon: String?
    let help: String
    var body: some View {
        HStack(spacing: 6) {
            if let icon { Image(systemName: icon).font(.system(size: 10, weight: .semibold)).foregroundStyle(tint) }
            if !name.isEmpty { Text(name).font(Theme.ui(11)).foregroundStyle(Theme.faint) }
            Text(value).font(Theme.mono(11)).foregroundStyle(tint).contentTransition(.numericText())
        }
        .lineLimit(1).fixedSize().padding(.horizontal, 9).frame(height: 22).background(Theme.fill, in: Capsule()).help(help).accessibilityElement(children: .combine)
    }
}

/// Who draws for the guest, and how often it gave its display a new picture.
struct Graphics {
    let w: Workspace
    private var on: Bool { w.isLive && w.screen.w > 0 && w.renderer != nil }
    var metal: Bool { w.renderer?.isEmpty == false }
    var name: String? { on ? metal ? "Metal 3D (virgl)" : "CPU 2D" : nil }
    var tint: Color { metal ? Theme.good : Theme.warn }
    var rate: String? { on ? w.phase == .paused || w.fps < 0.5 ? "idle" : String(format: "%.0f FPS", w.fps) : nil }
    var help: String {
        metal ? "The guest's OpenGL goes through virtio-gpu and virglrenderer to this renderer: \(w.renderer ?? "")" : "The guest has no 3D GPU: its own processors draw, and the picture is copied."
    }
}

struct Telemetry: View {
    @ObservedObject var w: Workspace
    @ObservedObject var store: Store
    var body: some View {
        HStack(spacing: 6) {
            if w.resumed { Gauge(name: "Restore", value: milliseconds(w.restoreMs), help: "From the saved machine to a running one. Its memory is mapped copy-on-write.") }
            else { Gauge(name: "Boot", value: milliseconds(w.bootMs), help: "From the kernel's entry to the shell's prompt") }
            if let d = w.desktopMs { Gauge(name: "Desktop", value: milliseconds(d), help: "From the start of the machine to a finished desktop") }
            if let s = w.switchMs { Gauge(name: "Mode switch", value: milliseconds(s), help: "The last move to another mode: saved, stopped, and running again") }
            Gauge(name: "Compile", value: milliseconds(w.compileMs), help: "Time to have the kernel's machine code. It is compiled once and then comes from a cache; the Hypervisor and AOT modes compile nothing.")
            let g = Graphics(w: w)
            if let n = g.name { Gauge(name: "", value: n, tint: g.tint, icon: g.metal ? "cube.fill" : "cpu", help: g.help) }
            if let r = g.rate { Gauge(name: "Guest", value: r, help: "New pictures that the guest gave its display in the last second. A desktop on which nothing moves draws none.") }
            Gauge(name: "CPU", value: w.isLive ? String(format: "%.1f / %d", w.cores, w.spec.cpus) : "–", help: "Cores that the machine's process uses, of the CPUs it has")
            Gauge(name: "RSS", value: w.rss > 0 ? String(format: "%.0f MiB", w.rss) : "–", help: "Resident memory of the machine's process")
            Spacer(minLength: 0)
            if store.captured { Gauge(name: "", value: "Keyboard captured · ⌃⌘K", tint: Theme.accent, icon: "keyboard", help: "Every key goes to the guest until ⌃⌘K") }
            if w.engine == .aot, let n = w.execMaps {
                Gauge(name: "", value: n == 0 ? "0 PROT_EXEC · 0 MAP_JIT" : "\(n) executable maps", tint: n == 0 ? Mode.aot.tint : Theme.bad, icon: n == 0 ? "lock.shield.fill" : "exclamationmark.triangle.fill",
                      help: "Checked every two seconds: the helper walks the kernel's list of its own memory and finds no executable mapping besides signed files.")
            }
            let f = BuildFacts.shared
            Gauge(name: "", value: "\(f.trap_sites) traps · \(f.unsafe_blocks) unsafe", tint: f.verified ? Theme.good : Theme.warn, icon: f.verified ? "checkmark.seal.fill" : "exclamationmark.triangle.fill",
                  help: "The WebGPU core that draws this window's pictures: trap sites and unsafe blocks as counted by the CleverLang compiler. \(f.laws_proven) of \(f.laws_total) laws proven for this build.")
        }
        .padding(.horizontal, 12).frame(height: 36).background(Theme.base).overlay(alignment: .top) { Hairline() }.clipped()
    }
}

// MARK: - Panes

/// What lies over the screen while there is nothing to show on it.
struct ScreenCover: View {
    @ObservedObject var w: Workspace
    let terminal: () -> Void
    private var waiting: Bool { [.compiling, .booting].contains(w.phase) || (w.phase == .running && w.screen.w == 0 && w.spec.guest != .linux) }
    var body: some View {
        ZStack {
            if let a = w.activity, w.phase == .running, w.screen.w > 0 {
                VStack { HStack(spacing: 9) { ProgressView().controlSize(.small); Text(a).font(Theme.ui(12, .medium)).foregroundStyle(Theme.text) }
                    .padding(.horizontal, 14).padding(.vertical, 9).background(.ultraThinMaterial, in: Capsule()).overlay(Capsule().strokeBorder(Theme.hairline)).padding(.top, 40); Spacer() }
            } else if waiting {
                solid {
                    ProgressView().controlSize(.regular)
                    Text(w.activity ?? w.status).font(Theme.ui(14, .medium)).foregroundStyle(Theme.text)
                    Text(w.spec.guest == .omarchy && !w.resumed ? "The first start takes a while. Later ones resume in a moment." : "\(w.engine.title) · \(w.shape)").font(Theme.ui(12)).foregroundStyle(Theme.dim)
                }
            } else if case .failed(let why) = w.phase {
                solid {
                    Image(systemName: "exclamationmark.triangle").font(.system(size: 26)).foregroundStyle(Theme.bad)
                    Text(why).font(Theme.ui(13)).foregroundStyle(Theme.text).multilineTextAlignment(.center).frame(maxWidth: 420)
                    Button("Start again") { w.start() }.buttonStyle(QuietButton())
                }
            } else if w.phase == .off {
                solid {
                    Image(systemName: w.spec.guest.icon).font(.system(size: 34, weight: .light)).foregroundStyle(w.spec.mode.tint)
                    Text(w.spec.name).font(Theme.ui(20, .semibold)).foregroundStyle(Theme.text)
                    Text("\(w.spec.mode.title) · \(w.shape)").font(Theme.ui(12)).foregroundStyle(Theme.dim)
                    HStack {
                        Button(Files.exists(w.state(w.spec.mode)) ? "Resume" : "Start") { w.start() }.buttonStyle(FilledButton(tint: w.spec.mode.tint)).keyboardShortcut(.defaultAction)
                        if Files.exists(w.state(w.spec.mode)) { Button("Start from the kernel") { w.start(fresh: true) }.buttonStyle(QuietButton()) }
                    }
                    .padding(.top, 4)
                }
            } else if w.spec.guest == .linux, w.screen.w == 0 {
                solid {
                    Image(systemName: "display").font(.system(size: 30, weight: .light)).foregroundStyle(Theme.faint)
                    Text("This machine draws nothing").font(Theme.ui(14, .medium)).foregroundStyle(Theme.text)
                    Text("Its screen appears when a program opens /dev/fb0.").font(Theme.ui(12)).foregroundStyle(Theme.dim)
                    Button("Show its terminal", action: terminal).buttonStyle(QuietButton())
                }
            } else if w.phase == .paused {
                Color.black.opacity(0.45)
                Button { w.resume() } label: { Label("Resume", systemImage: "play.fill") }.buttonStyle(QuietButton())
            }
        }
        .animation(.easeOut(duration: 0.25), value: w.phase)
    }
    private func solid<C: View>(@ViewBuilder _ c: () -> C) -> some View {
        ZStack { Theme.base; VStack(spacing: 11, content: c) }.transition(.opacity)
    }
}

struct Panes: View {
    @ObservedObject var store: Store
    @ObservedObject var w: Workspace
    @State private var drawer = 250.0
    @State private var start: Double?
    private var screen: some View {
        ZStack { Color.black; Hosted(view: store.metal); ScreenCover(w: w) { store.pane = .terminal } }
    }
    private var console: some View { Hosted(view: w.terminal).background(Theme.base) }
    var body: some View {
        GeometryReader { g in
            switch store.pane {
            case .desktop: screen
            case .terminal: console
            case .split:
                let h = min(max(120, drawer), max(120, g.size.height - 200))
                VStack(spacing: 0) {
                    screen.frame(height: max(0, g.size.height - h - 27))
                    HStack(spacing: 8) {
                        Image(systemName: "terminal").font(.system(size: 10, weight: .semibold))
                        Text("Console").font(Theme.ui(11, .medium))
                        Spacer()
                        Text("\(w.terminal.screen.cols)×\(w.terminal.screen.rows)").font(Theme.mono(10)).foregroundStyle(Theme.faint)
                    }
                    .foregroundStyle(Theme.dim).padding(.horizontal, 14).frame(height: 27).background(Theme.raised)
                    .overlay(alignment: .top) { Hairline() }.overlay(alignment: .bottom) { Hairline() }.contentShape(Rectangle())
                    .gesture(DragGesture(coordinateSpace: .global).onChanged { d in
                        if start == nil { start = h }
                        drawer = min(max(120, start! - d.translation.height), max(120, g.size.height - 200))
                    }.onEnded { _ in start = nil })
                    .onHover { $0 ? NSCursor.resizeUpDown.push() : NSCursor.pop() }
                    console.frame(height: h)
                }
            }
        }
    }
}

/// The name of the mode, over a window that shows nothing else. It leaves when the pointer rests elsewhere.
struct PresentationPill: View {
    @ObservedObject var w: Workspace
    let leave: () -> Void
    @State private var shown = true
    @State private var hide: DispatchWorkItem?
    private func later() {
        hide?.cancel()
        let work = DispatchWorkItem { withAnimation(.easeInOut(duration: 0.5)) { shown = false } }
        hide = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5, execute: work)
    }
    var body: some View {
        HStack(spacing: 10) {
            Pulse(color: w.spec.mode.tint, active: w.phase == .running)
            Text(w.spec.mode.title).font(Theme.ui(12, .semibold)).foregroundStyle(Theme.text)
            Text(w.spec.mode.tag).font(Theme.mono(11)).foregroundStyle(w.spec.mode.tint)
            let g = Graphics(w: w)
            if let n = g.name { Text(n).font(Theme.mono(11)).foregroundStyle(g.tint).help(g.help) }
            if let r = g.rate { Text(r).font(Theme.mono(11)).foregroundStyle(Theme.dim).contentTransition(.numericText()) }
            IconButton(icon: "xmark", help: "Leave presentation mode (⌘⇧H)", size: 20, run: leave)
        }
        .padding(.leading, 14).padding(.trailing, 6).frame(height: 34).background(.ultraThinMaterial, in: Capsule()).overlay(Capsule().strokeBorder(Theme.hairline))
        .shadow(color: .black.opacity(0.35), radius: 18, y: 6).opacity(shown ? 1 : 0)
        .padding(.top, 14).padding(.horizontal, 60).padding(.bottom, 10).contentShape(Rectangle())
        .onHover { over in if over { hide?.cancel(); withAnimation(.easeOut(duration: 0.15)) { shown = true } } else { later() } }
        .onAppear(perform: later)
    }
}

struct ContentView: View {
    @ObservedObject var store: Store
    var body: some View {
        HStack(spacing: 0) {
            if store.sidebar, !store.presenting { Sidebar(store: store).transition(.move(edge: .leading)) }
            ZStack(alignment: .top) {
                Theme.base
                if !store.launcher, let w = store.current {
                    VStack(spacing: 0) {
                        if !store.presenting { TopBar(store: store, w: w) }
                        Panes(store: store, w: w)
                        if !store.presenting { Telemetry(w: w, store: store) }
                    }
                    if store.presenting { PresentationPill(w: w) { store.presenting = false } }
                } else { Launcher(store: store) }
            }
        }
        .background(Theme.base.opacity(store.sidebar && !store.presenting ? 0 : 1)).ignoresSafeArea().preferredColorScheme(.dark).tint(Theme.accent)
        .alert("Delete \(store.deleting?.spec.name ?? "")?", isPresented: Binding(get: { store.deleting != nil }, set: { if !$0 { store.deleting = nil } }), presenting: store.deleting) { w in
            Button("Delete", role: .destructive) { store.delete(w) }
            Button("Cancel", role: .cancel) {}
        } message: { w in
            Text(w.savedBytes > 0 ? "Its saved sessions (\(ByteCountFormatter.string(fromByteCount: w.savedBytes, countStyle: .file))) are deleted too. This cannot be undone." : "This cannot be undone.")
        }
    }
}
