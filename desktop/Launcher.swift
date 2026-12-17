// New workspace: which guest, in which mode, and how large.
import SwiftUI

struct Launcher: View {
    @ObservedObject var store: Store
    @State private var mode = Mode.sfi
    @State private var cpus = min(8, max(2, ProcessInfo.processInfo.activeProcessorCount - 2))
    @State private var memory = 3
    @State private var resolution: Resolution?        // nil: as large as the window, pixel for pixel
    @State private var network = true
    @State private var linuxMode = Mode.wasm

    private var omarchy: Spec { Spec(name: "Omarchy", guest: .omarchy, mode: mode, cpus: cpus, memory: memory * 1024, resolution: resolution ?? Resolution.all[0], fit: resolution == nil, network: network) }

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                if !store.sidebar { IconButton(icon: "sidebar.left", help: "Show the sidebar (⌘\\)") { withAnimation(Theme.spring) { store.sidebar = true } }.padding(.leading, 68) }
                Spacer()
                if !store.workspaces.isEmpty { IconButton(icon: "xmark", help: "Close (Esc)") { store.launcher = false }.keyboardShortcut(.cancelAction) }
            }
            .frame(height: 52).padding(.horizontal, 14).background(WindowDrag())
            ScrollView {
                VStack(alignment: .leading, spacing: 20) {
                    VStack(alignment: .leading, spacing: 5) {
                        Text("New workspace").font(Theme.ui(28, .bold)).foregroundStyle(Theme.text)
                        Text("Pick a guest. You can change its execution mode at any time, also while it runs.").font(Theme.ui(14)).foregroundStyle(Theme.dim)
                    }
                    hero
                    HStack(alignment: .top, spacing: 14) { linux; android }.fixedSize(horizontal: false, vertical: true)
                }
                .frame(maxWidth: 980).padding(.horizontal, 36).padding(.bottom, 36).frame(maxWidth: .infinity)
            }
            .scrollIndicators(.never)
        }
        .background(Theme.base)
    }

    private var hero: some View {
        VStack(alignment: .leading, spacing: 18) {
            HStack(alignment: .top) {
                title("Omarchy ARM64", Files.renderer == nil ? "The full Hyprland desktop. This build has no 3D renderer, so its CPUs draw." : "The full Hyprland desktop, its OpenGL drawn by the Mac's GPU with Metal", "macwindow.on.rectangle", mode.tint)
                Spacer()
                start("Launch", mode.tint, Files.missing(.omarchy, mode)) { store.create(omarchy) }.keyboardShortcut(.defaultAction)
            }
            HStack(spacing: 10) { ForEach(Mode.allCases) { m in modeTile(m) } }.fixedSize(horizontal: false, vertical: true)
            HStack(alignment: .top, spacing: 28) {
                stepper("CPU cores", $cpus, 1...16, "\(cpus)")
                stepper("Memory", $memory, 1...16, "\(memory) GiB")
                VStack(alignment: .leading, spacing: 7) {
                    label("Display")
                    Segments(items: [nil] + Resolution.all.map(Optional.some), selection: resolution, help: { $0 == nil ? "As large as the window, at the display's full resolution" : "" }, pick: { resolution = $0 }) { Text($0?.label ?? "Retina").font(Theme.mono(11)) }
                }
                VStack(alignment: .leading, spacing: 7) {
                    label("Network")
                    Toggle("", isOn: $network).toggleStyle(.switch).controlSize(.small).labelsHidden().frame(height: 32).accessibilityLabel("Network")
                }
                Spacer(minLength: 0)
            }
            if let hint { Label(hint, systemImage: "info.circle").font(Theme.ui(12)).foregroundStyle(Theme.dim) }
        }
        .padding(22).card(18, stroke: mode.tint.opacity(0.28)).animation(Theme.spring, value: mode)
    }
    private var hint: String? {
        if let why = Files.missing(.omarchy, mode) { return why }
        if memory >= 4, mode != .hv { return "A wasm32 kernel addresses just under 4 GiB, and so does this mode. The rest is used in the Hypervisor mode." }
        if memory < 2 { return "The desktop is tight in 1 GiB. The Hypervisor mode gives it 2 GiB." }
        if mode == .aot { return "AOT draws with the GPU too, but interprets every guest program, so they start slowly. Its first start is prepared by ARM64 SFI." }
        return nil
    }
    private func modeTile(_ m: Mode) -> some View {
        let on = m == mode, missing = Files.missing(.omarchy, m)
        return Button { mode = m } label: {
            VStack(alignment: .leading, spacing: 8) {
                HStack { Image(systemName: m.icon).font(.system(size: 13, weight: .semibold)).foregroundStyle(m.tint); Spacer(); Text(m.tag).font(Theme.mono(10)).foregroundStyle(m.tint) }
                Text(m.title).font(Theme.ui(13, .semibold)).foregroundStyle(Theme.text)
                Text(m.detail).font(Theme.ui(11)).foregroundStyle(Theme.dim).multilineTextAlignment(.leading).fixedSize(horizontal: false, vertical: true)
                Spacer(minLength: 0)
            }
            .padding(13).frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .card(12, fill: on ? m.tint.opacity(0.09) : Theme.fill, stroke: on ? m.tint.opacity(0.6) : Theme.hairline).contentShape(Rectangle())
        }
        .buttonStyle(.plain).opacity(missing == nil ? 1 : 0.5).help(missing ?? m.title).accessibilityAddTraits(on ? .isSelected : [])
    }

    private var linux: some View {
        VStack(alignment: .leading, spacing: 16) {
            title("Bare Linux", linuxMode == .hv ? "Linux 7.3.9 and a BusyBox shell" : "Linux 7.3.8 and a BusyBox shell, ready in a blink", "terminal.fill", linuxMode.tint)
            Spacer(minLength: 0)
            HStack {
                Segments(items: Mode.allCases, selection: linuxMode, tint: { $0.tint }, enabled: { Files.missing(.linux, $0) == nil }, help: { $0.title }, pick: { linuxMode = $0 }) { Text($0.short).font(Theme.mono(11, .semibold)) }
                Spacer()
                start("Boot", linuxMode.tint, Files.missing(.linux, linuxMode)) { store.create(Spec(name: "Linux", guest: .linux, mode: linuxMode, cpus: 2, memory: 512)) }
            }
        }
        .padding(20).frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading).card(18)
    }
    private var android: some View {
        let missing = Files.missing(.android, .wasm)
        return VStack(alignment: .leading, spacing: 16) {
            title("Android 17", missing ?? "wasmdroid on 4 CPUs, its 3D drawn with Metal", "iphone.gen3", Theme.good)
            Spacer(minLength: 0)
            HStack { ModePill(mode: .wasm); Spacer(); start("Open", Theme.good, missing) { store.create(Spec(name: "Android", guest: .android, mode: .wasm, cpus: 4, memory: 2048)) } }
        }
        .padding(20).frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading).card(18).opacity(missing == nil ? 1 : 0.6)
    }

    private func title(_ name: String, _ text: String, _ icon: String, _ tint: Color) -> some View {
        HStack(spacing: 13) {
            Image(systemName: icon).font(.system(size: 19, weight: .medium)).foregroundStyle(tint).frame(width: 44, height: 44).background(tint.opacity(0.13), in: RoundedRectangle(cornerRadius: 11, style: .continuous))
            VStack(alignment: .leading, spacing: 3) {
                Text(name).font(Theme.ui(17, .semibold)).foregroundStyle(Theme.text)
                Text(text).font(Theme.ui(12)).foregroundStyle(Theme.dim).fixedSize(horizontal: false, vertical: true)
            }
        }
    }
    private func start(_ t: String, _ tint: Color, _ missing: String?, _ run: @escaping () -> Void) -> some View {
        Button(t, action: run).buttonStyle(FilledButton(tint: tint)).disabled(missing != nil).opacity(missing == nil ? 1 : 0.4).help(missing ?? "")
    }
    private func label(_ s: String) -> some View { Text(s).font(Theme.ui(11, .medium)).foregroundStyle(Theme.faint) }
    private func stepper(_ name: String, _ v: Binding<Int>, _ range: ClosedRange<Int>, _ text: String) -> some View {
        VStack(alignment: .leading, spacing: 7) {
            label(name)
            HStack(spacing: 2) {
                IconButton(icon: "minus", help: "Less", enabled: v.wrappedValue > range.lowerBound) { v.wrappedValue -= 1 }
                Text(text).font(Theme.mono(12, .semibold)).foregroundStyle(Theme.text).frame(width: 54)
                IconButton(icon: "plus", help: "More", enabled: v.wrappedValue < range.upperBound) { v.wrappedValue += 1 }
            }
            .padding(3).card(10, fill: Theme.fill)
        }
        .accessibilityElement(children: .contain).accessibilityLabel(name)
    }
}
