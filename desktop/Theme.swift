// How CleverBox looks: one dark surface, hairlines, SF Pro and SF Mono, and a colour for each mode.
import AppKit
import SwiftUI

extension Color {
    init(hex: UInt32, _ alpha: Double = 1) {
        self.init(.sRGB, red: Double(hex >> 16 & 255) / 255, green: Double(hex >> 8 & 255) / 255, blue: Double(hex & 255) / 255, opacity: alpha)
    }
}

enum Theme {
    static let base = Color(hex: 0x0B0D11), raised = Color(hex: 0x12151B), high = Color(hex: 0x1A1E26)
    static let hairline = Color.white.opacity(0.08), fill = Color.white.opacity(0.05), hover = Color.white.opacity(0.08)
    static let text = Color.white.opacity(0.93), dim = Color.white.opacity(0.58), faint = Color.white.opacity(0.36)
    static let good = Color(hex: 0x34D399), warn = Color(hex: 0xFBBF24), bad = Color(hex: 0xF87171), accent = Color(hex: 0x8AB4FF)
    static let spring = Animation.spring(response: 0.32, dampingFraction: 0.86)
    static func mono(_ size: CGFloat, _ weight: Font.Weight = .medium) -> Font { .system(size: size, weight: weight, design: .monospaced).monospacedDigit() }
    static func ui(_ size: CGFloat, _ weight: Font.Weight = .regular) -> Font { .system(size: size, weight: weight) }
}

extension Mode {
    var tint: Color {
        switch self {
        case .wasm: Color(hex: 0xA78BFA)
        case .sfi: Color(hex: 0x22D3EE)
        case .hv: Color(hex: 0x34D399)
        case .aot: Color(hex: 0xFBBF24)
        }
    }
}

/// A little of what is behind the window, under enough of the surface colour to stay dark on any wallpaper.
struct Glass: View { var body: some View { Blur().overlay(Theme.base.opacity(0.74)) } }
struct Blur: NSViewRepresentable {
    var material = NSVisualEffectView.Material.sidebar
    func makeNSView(context: Context) -> NSVisualEffectView {
        let v = NSVisualEffectView()
        (v.material, v.blendingMode, v.state) = (material, .behindWindow, .active)
        return v
    }
    func updateNSView(_ v: NSVisualEffectView, context: Context) {}
}

/// The empty parts of the top bar move the window, as a title bar does.
struct WindowDrag: NSViewRepresentable {
    final class Handle: NSView {
        override var mouseDownCanMoveWindow: Bool { true }
        override func mouseDown(with e: NSEvent) { if e.clickCount == 2 { window?.performZoom(nil) } else { window?.performDrag(with: e) } }
    }
    func makeNSView(context: Context) -> Handle { Handle() }
    func updateNSView(_ v: Handle, context: Context) {}
}

struct Hosted<V: NSView>: NSViewRepresentable {
    let view: V
    func makeNSView(context: Context) -> NSView { let box = NSView(); put(box); return box }
    func updateNSView(_ box: NSView, context: Context) { if view.superview !== box { put(box) } }
    private func put(_ box: NSView) {
        box.subviews.forEach { $0.removeFromSuperview() }
        box.clipsToBounds = true        // since macOS 14 a view may draw outside of itself
        view.clipsToBounds = true
        view.frame = box.bounds
        view.autoresizingMask = [.width, .height]
        box.addSubview(view)
    }
}

struct Hairline: View {
    var vertical = false
    var body: some View { Rectangle().fill(Theme.hairline).frame(width: vertical ? 1 : nil, height: vertical ? nil : 1) }
}

struct Card: ViewModifier {
    var radius = 12.0, fill = Theme.raised, stroke = Theme.hairline
    func body(content: Content) -> some View {
        content.background(fill, in: RoundedRectangle(cornerRadius: radius, style: .continuous))
            .overlay(RoundedRectangle(cornerRadius: radius, style: .continuous).strokeBorder(stroke, lineWidth: 1))
    }
}
extension View {
    func card(_ radius: Double = 12, fill: Color = Theme.raised, stroke: Color = Theme.hairline) -> some View { modifier(Card(radius: radius, fill: fill, stroke: stroke)) }
}

struct ModePill: View {
    let mode: Mode
    var body: some View {
        Text(mode.short).font(Theme.mono(9.5, .bold)).foregroundStyle(mode.tint).padding(.horizontal, 6).padding(.vertical, 2.5)
            .background(mode.tint.opacity(0.14), in: Capsule()).overlay(Capsule().strokeBorder(mode.tint.opacity(0.35), lineWidth: 1))
            .accessibilityLabel(mode.title)
    }
}

/// A dot that breathes while something is going on.
struct Pulse: View {
    let color: Color, active: Bool
    @State private var big = false
    var body: some View {
        ZStack {
            if active {
                Circle().fill(color.opacity(0.35)).scaleEffect(big ? 2.3 : 1).opacity(big ? 0 : 1)
                    .onAppear { withAnimation(.easeOut(duration: 1.4).repeatForever(autoreverses: false)) { big = true } }
            }
            Circle().fill(color)
        }
        .frame(width: 7, height: 7)
    }
}

struct IconButton: View {
    let icon: String, help: String
    var tint = Theme.dim, size = 26.0, enabled = true
    let run: () -> Void
    @State private var over = false
    var body: some View {
        Button(action: run) {
            Image(systemName: icon).font(.system(size: size * 0.46, weight: .medium)).foregroundStyle(over && enabled ? Theme.text : tint)
                .frame(width: size, height: size).background(over && enabled ? Theme.hover : .clear, in: RoundedRectangle(cornerRadius: 7, style: .continuous))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain).disabled(!enabled).opacity(enabled ? 1 : 0.35).onHover { over = $0 }.help(help).accessibilityLabel(help)
    }
}

struct FilledButton: ButtonStyle {
    var tint = Color.white
    func makeBody(configuration c: Configuration) -> some View {
        c.label.font(Theme.ui(13, .semibold)).foregroundStyle(Theme.base).padding(.horizontal, 16).padding(.vertical, 8)
            .background(tint.opacity(c.isPressed ? 0.75 : 1), in: RoundedRectangle(cornerRadius: 9, style: .continuous))
    }
}
struct QuietButton: ButtonStyle {
    func makeBody(configuration c: Configuration) -> some View {
        c.label.font(Theme.ui(13, .medium)).foregroundStyle(Theme.text).padding(.horizontal, 14).padding(.vertical, 8)
            .card(9, fill: c.isPressed ? Theme.hover : Theme.fill)
    }
}

/// Choices side by side, with one highlight that slides between them.
struct Segments<T: Hashable, L: View>: View {
    let items: [T]
    let selection: T
    var tint: (T) -> Color = { _ in .white }
    var enabled: (T) -> Bool = { _ in true }
    var help: (T) -> String = { _ in "" }
    let pick: (T) -> Void
    @ViewBuilder let label: (T) -> L
    @Namespace private var space
    var body: some View {
        HStack(spacing: 2) {
            ForEach(items, id: \.self) { i in
                let on = i == selection
                Button { pick(i) } label: {
                    label(i).foregroundStyle(on ? tint(i) : Theme.dim).padding(.horizontal, 11).frame(height: 26)
                        .background { if on { RoundedRectangle(cornerRadius: 7, style: .continuous).fill(tint(i).opacity(0.15)).matchedGeometryEffect(id: "on", in: space) } }
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain).disabled(!enabled(i)).opacity(enabled(i) ? 1 : 0.35).help(help(i)).accessibilityAddTraits(on ? .isSelected : [])
            }
        }
        .padding(3).card(10, fill: Theme.fill).fixedSize().animation(Theme.spring, value: selection)
    }
}
