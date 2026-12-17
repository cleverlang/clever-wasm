// The Linux console: a small VT100/xterm emulator and its AppKit view.
import AppKit

struct Cell: Equatable {
    var ch: UInt32 = 32
    var fg: UInt32 = Palette.foreground
    var bg: UInt32 = Palette.background
    var bold = false, inverse = false, underline = false
}

enum Palette {
    static let foreground: UInt32 = 0xD6DEEB
    static let background: UInt32 = 0x0B0D11
    static let base: [UInt32] = [0x1B2028, 0xF07178, 0x7FD88F, 0xFFCB6B, 0x6CB6FF, 0xC792EA, 0x5CD3E0, 0xC8D0DA,
                                 0x5C6773, 0xFF8B92, 0xA5E8B0, 0xFFE08A, 0x9CD0FF, 0xDDB0F6, 0x8FE6EF, 0xFFFFFF]
    static func indexed(_ i: Int) -> UInt32 {
        if i < 16 { return base[max(0, i)] }
        if i >= 232 { let v = UInt32(8 + 10 * min(i - 232, 23)); return v << 16 | v << 8 | v }
        let c = i - 16, level: (Int) -> UInt32 = { $0 == 0 ? 0 : UInt32(55 + 40 * $0) }
        return level(c / 36) << 16 | level(c / 6 % 6) << 8 | level(c % 6)
    }
}

/// Screen contents and escape sequence interpreter. A value type, so a machine snapshot can keep a copy.
struct TerminalScreen {
    private(set) var rows: Int, cols: Int
    private(set) var grid: [[Cell]]
    private(set) var history: [[Cell]] = []
    private(set) var row = 0, col = 0
    private(set) var cursorVisible = true, applicationKeys = false, bracketedPaste = false
    private var pen = Cell(), saved = (0, 0, Cell()), top = 0, bottom: Int, wrapPending = false
    private var other: (grid: [[Cell]], row: Int, col: Int)?
    private var state = State.ground, params: [Int] = [], digits = false, prefix: UInt8 = 0
    private var utf8: UInt32 = 0, utf8Left = 0
    private enum State { case ground, escape, csi, osc, oscEscape, charset }
    /// Bytes the terminal answers (cursor position reports); drained by the owner.
    var reply = ""

    init(rows: Int, cols: Int) {
        self.rows = rows; self.cols = cols; bottom = rows - 1
        grid = Array(repeating: Array(repeating: Cell(), count: cols), count: rows)
    }

    private var blank: Cell { var c = Cell(); c.bg = pen.bg; return c }

    mutating func resize(rows r: Int, cols c: Int) {
        guard r > 0, c > 0, r != rows || c != cols else { return }
        func fit(_ line: [Cell]) -> [Cell] { line.count >= c ? Array(line.prefix(c)) : line + Array(repeating: Cell(), count: c - line.count) }
        grid = grid.map(fit)
        if row >= r {                                   // keep the cursor line on screen
            let drop = row - r + 1
            history += grid.prefix(drop)
            grid.removeFirst(drop)
            row -= drop
        }
        while grid.count < r { grid.append(Array(repeating: Cell(), count: c)) }
        grid.removeLast(grid.count - r)
        if var o = other {
            o.grid = o.grid.map(fit)
            while o.grid.count < r { o.grid.append(Array(repeating: Cell(), count: c)) }
            o.grid.removeLast(o.grid.count - r)
            o.row = min(o.row, r - 1); o.col = min(o.col, c - 1)
            other = o
        }
        rows = r; cols = c; top = 0; bottom = r - 1
        col = min(col, c - 1); wrapPending = false
    }

    mutating func feed(_ bytes: [UInt8]) { for b in bytes { feed(b) } }

    private mutating func feed(_ b: UInt8) {
        switch state {
        case .ground:
            if utf8Left > 0 {
                if b & 0xC0 == 0x80 {
                    utf8 = utf8 << 6 | UInt32(b & 0x3F); utf8Left -= 1
                    if utf8Left == 0 { put(utf8) }
                    return
                }
                utf8Left = 0
            }
            switch b {
            case 0x1B: state = .escape
            case 0x0D: col = 0; wrapPending = false
            case 0x0A, 0x0B, 0x0C: lineFeed()
            case 0x08: if col > 0 { col -= 1 }; wrapPending = false
            case 0x09: col = min(cols - 1, (col / 8 + 1) * 8)
            case 0x20...0x7E: put(UInt32(b))
            case 0xC2...0xDF: utf8 = UInt32(b & 0x1F); utf8Left = 1
            case 0xE0...0xEF: utf8 = UInt32(b & 0x0F); utf8Left = 2
            case 0xF0...0xF4: utf8 = UInt32(b & 0x07); utf8Left = 3
            default: break
            }
        case .escape:
            state = .ground
            switch b {
            case 0x5B: state = .csi; params = []; digits = false; prefix = 0
            case 0x5D, 0x50: state = .osc
            case 0x28, 0x29, 0x23: state = .charset
            case 0x37: saved = (row, col, pen)
            case 0x38: (row, col, pen) = saved; row = min(row, rows - 1); col = min(col, cols - 1)
            case 0x44: lineFeed()
            case 0x45: col = 0; lineFeed()
            case 0x4D: if row == top { scroll(down: 1) } else if row > 0 { row -= 1 }
            case 0x63: self = TerminalScreen(rows: rows, cols: cols)
            default: break
            }
        case .charset: state = .ground
        case .osc: if b == 0x07 { state = .ground } else if b == 0x1B { state = .oscEscape }
        case .oscEscape: state = b == 0x1B ? .oscEscape : .ground
        case .csi:
            switch b {
            case 0x30...0x39:
                if !digits { params.append(0); digits = true }
                params[params.count - 1] = min(99999, params[params.count - 1] * 10 + Int(b - 48))
            case 0x3B, 0x3A: if !digits { params.append(0) }; digits = false
            case 0x3C...0x3F: prefix = b
            case 0x40...0x7E: state = .ground; if params.count <= 64 { csi(b) }
            case 0x1B: state = .escape
            default: break
            }
        }
    }

    private mutating func put(_ c: UInt32) {
        if wrapPending { col = 0; lineFeed() }
        var cell = pen
        cell.ch = c
        grid[row][col] = cell
        if col == cols - 1 { wrapPending = true } else { col += 1 }
    }

    private mutating func lineFeed() {
        wrapPending = false
        if row == bottom { scroll(up: 1) } else if row < rows - 1 { row += 1 }
    }

    private mutating func scroll(up n: Int) {
        for _ in 0..<min(n, bottom - top + 1) {
            let line = grid.remove(at: top)
            if top == 0 && other == nil {
                history.append(line)
                if history.count > 4000 { history.removeFirst(500) }
            }
            grid.insert(Array(repeating: blank, count: cols), at: bottom)
        }
    }

    private mutating func scroll(down n: Int) {
        for _ in 0..<min(n, bottom - top + 1) {
            grid.remove(at: bottom)
            grid.insert(Array(repeating: blank, count: cols), at: top)
        }
    }

    private mutating func erase(_ r: Int, _ range: Range<Int>) { for c in range.clamped(to: 0..<cols) { grid[r][c] = blank } }

    private mutating func csi(_ f: UInt8) {
        func arg(_ i: Int, _ d: Int = 1) -> Int { i < params.count && params[i] > 0 ? params[i] : d }
        let n = arg(0)
        if f != 0x6D { wrapPending = false }
        switch f {
        case 0x41: row = max(row >= top ? top : 0, row - n)
        case 0x42, 0x65: row = min(row <= bottom ? bottom : rows - 1, row + n)
        case 0x43, 0x61: col = min(cols - 1, col + n)
        case 0x44: col = max(0, col - n)
        case 0x45: row = min(rows - 1, row + n); col = 0
        case 0x46: row = max(0, row - n); col = 0
        case 0x47, 0x60: col = min(cols, n) - 1
        case 0x64: row = min(rows, n) - 1
        case 0x48, 0x66: row = min(rows, n) - 1; col = min(cols, arg(1)) - 1
        case 0x4A:
            let m = arg(0, 0)
            if m == 0 { erase(row, col..<cols); for r in row + 1..<max(row + 1, rows) { erase(r, 0..<cols) } }
            else if m == 1 { for r in 0..<row { erase(r, 0..<cols) }; erase(row, 0..<col + 1) }
            else { for r in 0..<rows { erase(r, 0..<cols) }; if m == 3 { history = [] } }
        case 0x4B:
            let m = arg(0, 0)
            erase(row, m == 0 ? col..<cols : m == 1 ? 0..<col + 1 : 0..<cols)
        case 0x4C, 0x4D:
            guard row >= top, row <= bottom else { return }
            let keep = top
            top = row
            if f == 0x4C { scroll(down: n) } else { let h = history; scroll(up: n); history = h }
            top = keep
        case 0x50: for _ in 0..<min(n, cols - col) { grid[row].remove(at: col); grid[row].append(blank) }
        case 0x40: for _ in 0..<min(n, cols - col) { grid[row].insert(blank, at: col); grid[row].removeLast() }
        case 0x58: erase(row, col..<min(cols, col + n))
        case 0x53: scroll(up: n)
        case 0x54: scroll(down: n)
        case 0x72:
            let t = n - 1, b = arg(1, rows) - 1
            if t < b, b < rows { top = t; bottom = b; row = 0; col = 0 }
        case 0x73: saved = (row, col, pen)
        case 0x75: (row, col, pen) = saved; row = min(row, rows - 1); col = min(col, cols - 1)
        case 0x6E:
            if arg(0, 0) == 6 { reply += "\u{1B}[\(row + 1);\(col + 1)R" } else if arg(0, 0) == 5 { reply += "\u{1B}[0n" }
        case 0x63: if prefix == 0 { reply += "\u{1B}[?6c" }
        case 0x68, 0x6C:
            guard prefix == 0x3F else { return }
            for p in params { mode(p, f == 0x68) }
        case 0x6D: if prefix == 0 { sgr() }
        default: break
        }
    }

    private mutating func mode(_ p: Int, _ on: Bool) {
        switch p {
        case 1: applicationKeys = on
        case 25: cursorVisible = on
        case 2004: bracketedPaste = on
        case 47, 1047, 1049:
            if on, other == nil {
                other = (grid, row, col)
                grid = Array(repeating: Array(repeating: Cell(), count: cols), count: rows)
            } else if !on, let o = other { grid = o.grid; row = o.row; col = o.col; other = nil }
            top = 0; bottom = rows - 1
        default: break
        }
    }

    private mutating func sgr() {
        var i = 0
        if params.isEmpty { params = [0] }
        func extended() -> UInt32? {
            if i + 2 < params.count, params[i + 1] == 5 { defer { i += 2 }; return Palette.indexed(min(255, params[i + 2])) }
            if i + 4 < params.count, params[i + 1] == 2 {
                defer { i += 4 }
                return UInt32(min(255, params[i + 2])) << 16 | UInt32(min(255, params[i + 3])) << 8 | UInt32(min(255, params[i + 4]))
            }
            return nil
        }
        while i < params.count {
            let p = params[i]
            switch p {
            case 0: pen = Cell()
            case 1: pen.bold = true
            case 4: pen.underline = true
            case 7: pen.inverse = true
            case 22: pen.bold = false
            case 24: pen.underline = false
            case 27: pen.inverse = false
            case 30...37: pen.fg = Palette.base[p - 30]
            case 38: if let c = extended() { pen.fg = c }
            case 39: pen.fg = Palette.foreground
            case 40...47: pen.bg = Palette.base[p - 40]
            case 48: if let c = extended() { pen.bg = c }
            case 49: pen.bg = Palette.background
            case 90...97: pen.fg = Palette.base[p - 82]
            case 100...107: pen.bg = Palette.base[p - 92]
            default: break
            }
            i += 1
        }
    }

    /// Lines of history and screen, `count` of them, ending `back` lines above the bottom.
    func line(_ i: Int, back: Int) -> [Cell] {
        let k = history.count - back + i
        return k < 0 ? [] : k < history.count ? history[k] : grid[min(rows - 1, k - history.count)]
    }

    func text() -> String {
        (history + grid).map { String(String.UnicodeScalarView($0.compactMap { UnicodeScalar($0.ch) })).replacingOccurrences(of: " +$", with: "", options: .regularExpression) }
            .joined(separator: "\n")
    }
}

final class TerminalView: NSView {
    var screen = TerminalScreen(rows: 24, cols: 80) { didSet { needsDisplay = true } }
    var onInput: (([UInt8]) -> Void)?
    var onResize: ((Int, Int) -> Void)?
    private let font = NSFont.monospacedSystemFont(ofSize: 12.5, weight: .regular)
    private let boldFont = NSFont.monospacedSystemFont(ofSize: 12.5, weight: .semibold)
    private let inset = NSSize(width: 14, height: 12)
    private var back = 0, anchor: (Int, Int)?, head: (Int, Int)?
    private lazy var cell = NSSize(width: ("W" as NSString).size(withAttributes: [.font: font]).width, height: ceil(font.ascender - font.descender + 3))

    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { true }
    override func becomeFirstResponder() -> Bool { needsDisplay = true; return true }
    override func resignFirstResponder() -> Bool { needsDisplay = true; return true }
    override func isAccessibilityElement() -> Bool { true }
    override func accessibilityRole() -> NSAccessibility.Role? { .textArea }
    override func accessibilityLabel() -> String? { "Linux console" }
    override func accessibilityValue() -> Any? { screen.text() }

    func feed(_ bytes: [UInt8]) {
        screen.feed(bytes)
        let answer = screen.reply
        if !answer.isEmpty { screen.reply = ""; onInput?(Array(answer.utf8)) }
    }

    override func setFrameSize(_ size: NSSize) {
        super.setFrameSize(size)
        let c = max(20, Int((size.width - 2 * inset.width) / cell.width)), r = max(4, Int((size.height - 2 * inset.height) / cell.height))
        guard c != screen.cols || r != screen.rows else { return }
        screen.resize(rows: r, cols: c)
        onResize?(r, c)
    }

    private func color(_ v: UInt32) -> NSColor {
        NSColor(srgbRed: CGFloat(v >> 16 & 255) / 255, green: CGFloat(v >> 8 & 255) / 255, blue: CGFloat(v & 255) / 255, alpha: 1)
    }

    private func selected(_ r: Int, _ c: Int) -> Bool {
        guard let a = anchor, let h = head, a != h else { return false }
        let (from, to) = a < h ? (a, h) : (h, a)
        return (r, c) >= from && (r, c) < to
    }

    override func draw(_ dirty: NSRect) {
        color(Palette.background).setFill()
        dirty.fill()
        for r in 0..<screen.rows {
            let line = screen.line(r, back: back), y = inset.height + CGFloat(r) * cell.height
            var c = 0
            while c < line.count {
                var style = line[c]
                let sel = selected(r, c)
                let start = c
                var text = String.UnicodeScalarView()
                while c < line.count, selected(r, c) == sel {
                    var s = line[c]
                    s.ch = style.ch
                    if s != style { break }
                    text.append(UnicodeScalar(line[c].ch) ?? " ")
                    c += 1
                }
                if style.inverse { swap(&style.fg, &style.bg) }
                let rect = NSRect(x: inset.width + CGFloat(start) * cell.width, y: y, width: CGFloat(c - start) * cell.width, height: cell.height)
                if sel { NSColor.selectedTextBackgroundColor.setFill(); rect.fill() }
                else if style.bg != Palette.background { color(style.bg).setFill(); rect.fill() }
                guard text.contains(where: { $0 != " " }) || style.underline else { continue }
                var attr: [NSAttributedString.Key: Any] = [.font: style.bold ? boldFont : font, .foregroundColor: color(style.fg)]
                if style.underline { attr[.underlineStyle] = NSUnderlineStyle.single.rawValue }
                (String(text) as NSString).draw(at: NSPoint(x: rect.minX, y: y + 1), withAttributes: attr)
            }
        }
        guard screen.cursorVisible, back == 0 else { return }
        let box = NSRect(x: inset.width + CGFloat(screen.col) * cell.width, y: inset.height + CGFloat(screen.row) * cell.height, width: cell.width, height: cell.height)
        color(0x5CD3E0).withAlphaComponent(0.75).set()
        if window?.firstResponder === self { box.fill(using: .sourceOver) } else { box.insetBy(dx: 0.5, dy: 0.5).frame() }
    }

    override func scrollWheel(with e: NSEvent) {
        back = max(0, min(screen.history.count, back + Int((e.scrollingDeltaY / (e.hasPreciseScrollingDeltas ? 8 : 1)).rounded())))
        needsDisplay = true
    }

    private func position(_ e: NSEvent) -> (Int, Int) {
        let p = convert(e.locationInWindow, from: nil)
        return (max(0, min(screen.rows - 1, Int((p.y - inset.height) / cell.height))), max(0, min(screen.cols, Int(((p.x - inset.width) / cell.width).rounded()))))
    }
    override func mouseDown(with e: NSEvent) { window?.makeFirstResponder(self); anchor = position(e); head = anchor; needsDisplay = true }
    override func mouseDragged(with e: NSEvent) { head = position(e); needsDisplay = true }

    @objc func copy(_ sender: Any?) {
        var out: [String] = []
        for r in 0..<screen.rows {
            let line = screen.line(r, back: back)
            let cells = line.indices.filter { selected(r, $0) }.compactMap { UnicodeScalar(line[$0].ch) }
            if !cells.isEmpty { out.append(String(String.UnicodeScalarView(cells)).replacingOccurrences(of: " +$", with: "", options: .regularExpression)) }
        }
        guard !out.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(out.joined(separator: "\n"), forType: .string)
    }
    @objc func paste(_ sender: Any?) {
        guard let text = NSPasteboard.general.string(forType: .string) else { return }
        let s = text.replacingOccurrences(of: "\r\n", with: "\r").replacingOccurrences(of: "\n", with: "\r").replacingOccurrences(of: "\u{1B}", with: "")
        onInput?(Array((screen.bracketedPaste ? "\u{1B}[200~" + s + "\u{1B}[201~" : s).utf8))
    }

    override func keyDown(with e: NSEvent) {
        back = 0
        anchor = nil
        let arrow = screen.applicationKeys ? "\u{1B}O" : "\u{1B}["
        let special: [UInt16: String] = [123: arrow + "D", 124: arrow + "C", 125: arrow + "B", 126: arrow + "A", 115: "\u{1B}[H", 119: "\u{1B}[F",
                                         116: "\u{1B}[5~", 121: "\u{1B}[6~", 117: "\u{1B}[3~", 51: "\u{7F}", 36: "\r", 76: "\r", 53: "\u{1B}"]
        if let s = special[e.keyCode] { onInput?(Array(s.utf8)); return }
        guard !e.modifierFlags.contains(.command), let s = e.characters, !s.isEmpty else { super.keyDown(with: e); return }
        if s.unicodeScalars.contains(where: { (0xF700...0xF8FF).contains($0.value) }) { return }
        onInput?(Array(s.utf8))
    }
}
