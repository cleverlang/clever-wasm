// A workspace: what it is (Spec), the helper process that runs it, and what it keeps on disk.
import AppKit
import QuartzCore

func log(_ s: String) { FileHandle.standardError.write(Data((s + "\n").utf8)) }

/// How a workspace's Linux is executed. docs/CLEVERBOX_4MODE.md has the long explanation.
enum Mode: String, Codable, CaseIterable, Identifiable {
    case wasm, sfi, hv, aot
    var id: String { rawValue }
    var title: String { switch self { case .wasm: "Wasm Turbo"; case .sfi: "ARM64 SFI"; case .hv: "Hypervisor"; case .aot: "AOT Zero-JIT" } }
    var short: String { rawValue.uppercased() }
    var tag: String { switch self { case .wasm: "Tier-2 SSA"; case .sfi: "No QEMU"; case .hv: "Apple HV"; case .aot: "0 PROT_EXEC" } }
    var icon: String { switch self { case .wasm: "bolt.fill"; case .sfi: "cpu.fill"; case .hv: "square.stack.3d.up.fill"; case .aot: "lock.shield.fill" } }
    var detail: String {
        switch self {
        case .wasm: "Linux 7.3.8 as WebAssembly, compiled by the cleverWASM Tier-2 SSA JIT. Guest programs are translated by kwemu and compiled by the same JIT."
        case .sfi: "The same kernel. Guest ARM64 code is checked, copied into a software sandbox and runs on the CPU directly, with no QEMU and no hypervisor."
        case .hv: "A native ARM64 Linux 7.3.9 on Apple's Hypervisor.framework: hardware page tables, the Mac's own cores, and a virtio GPU drawn with Metal."
        case .aot: "Kernel and 3D renderer compiled ahead of time, guest programs interpreted. The process has no executable memory beyond signed files. Slowest mode."
        }
    }
    var helper: String { switch self { case .wasm, .sfi: "cleverbox-linux"; case .hv: "cleverbox-hv"; case .aot: "cleverbox-aot" } }
    /// Modes of one family run the same kernel, so a running machine can move between them.
    var family: String { self == .hv ? "native" : "unkernel" }
}

enum Guest: String, Codable, CaseIterable {
    case omarchy, linux, android
    var title: String { switch self { case .omarchy: "Omarchy ARM64"; case .linux: "Bare Linux"; case .android: "Android 17" } }
    var icon: String { switch self { case .omarchy: "macwindow.on.rectangle"; case .linux: "terminal.fill"; case .android: "iphone.gen3" } }
}

struct Resolution: Codable, Hashable {
    var w: Int, h: Int, scale = 1
    static let all = [Resolution(w: 1280, h: 800), Resolution(w: 1512, h: 982), Resolution(w: 1920, h: 1080), Resolution(w: 2560, h: 1600, scale: 2)]
    var label: String { "\(w)×\(h)" + (scale > 1 ? " @\(scale)x" : "") }
    /// What the Mac's display can show.
    static var rate: Int { min(120, max(60, NSScreen.main?.maximumFramesPerSecond ?? 60)) }
}

struct Spec: Codable, Identifiable, Equatable {
    var id = UUID()
    var name: String
    var guest: Guest
    var mode: Mode
    var cpus = 4, memory = 3072     // MiB
    var resolution = Resolution.all[0], fit = false     // fit: the guest's display follows the window, pixel for pixel
    var network = true
    var wasRunning = false
    static let wasmLimit = 4095     // wasm32 addresses: the unkernel modes end just below 4 GiB
    /// What the helper is given. A workspace of more than 4 GiB has them in the Hypervisor mode only.
    func memory(in mode: Mode) -> Int { mode == .hv ? max(memory, guest == .omarchy ? 2048 : 256) : min(memory, Self.wasmLimit) }
}

/// Files that a guest is made of. None of them is in this repository.
enum Files {
    static let env = ProcessInfo.processInfo.environment
    static let cache = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".cache/clever-wasm")
    static let home = env["CLEVERBOX_HOME"].map { URL(fileURLWithPath: $0) } ?? FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("CleverBox")
    static let omarchy = env["OMARCHY_IMAGE"].map { URL(fileURLWithPath: $0) } ?? cache.appendingPathComponent("omarchy/omarchy-arm64.erofs")
    static let resources = Bundle.main.resourceURL!
    static let kernel = resources.appendingPathComponent("unkernel.wasm")
    /// The native kernel comes with the app when it was built with one, or from build_guest.sh.
    static let native: URL = {
        let mine = resources.appendingPathComponent("hv")
        return exists(mine.appendingPathComponent("Image")) ? mine : cache.appendingPathComponent("hv/desktop")
    }()
    static let phone = env["WASMDROID_CACHE"].map { URL(fileURLWithPath: $0) } ?? cache.appendingPathComponent("wasmdroid")
    /// virglrenderer, which turns the guest's OpenGL into ANGLE's, which draws with Metal. Both come with the app.
    static let renderer: URL? = {
        let virgl = resources.appendingPathComponent("virgl.wasm"), angle = Bundle.main.bundleURL.appendingPathComponent("Contents/Frameworks/angle/libGLESv2.dylib")
        return exists(virgl) && exists(angle) ? virgl : nil
    }()
    static func helper(_ m: Mode) -> URL { Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/" + m.helper) }
    static func exists(_ u: URL) -> Bool { FileManager.default.isReadableFile(atPath: u.path) }

    struct Phone { var kernel: URL, renderer: URL, system: URL, data: URL, snapshot: URL }
    static func phone(_ cpus: Int) -> Phone {
        let page = phone.appendingPathComponent("page"), assets = page.appendingPathComponent("assets")
        let virgl = (try? FileManager.default.contentsOfDirectory(atPath: assets.path))?.first { $0.hasPrefix("virgl-") && !$0.contains(".") } ?? "virgl"
        let own = phone.appendingPathComponent("cleverbox/phone-1080-\(cpus).snap")     // made by tools/build_cleverbox.sh
        return Phone(kernel: page.appendingPathComponent("_android/unkernel.wasm"), renderer: assets.appendingPathComponent(virgl + "/virgl.wasm"),
                     system: phone.appendingPathComponent("android.img"), data: phone.appendingPathComponent("data-1080-\(cpus).img"),
                     snapshot: exists(own) ? own : phone.appendingPathComponent("phone-1080-\(cpus).snap"))
    }
    /// Why this guest cannot run in this mode here, or nil.
    static func missing(_ g: Guest, _ m: Mode, cpus: Int = 4) -> String? {
        if g == .android {
            if m != .wasm { return "Android's 3D renderer and kernel need the Wasm mode." }
            let p = phone(cpus)
            return [p.kernel, p.renderer, p.system, p.data, p.snapshot].allSatisfy(exists) ? nil : "Run tools/fetch_wasmdroid.sh to download the phone."
        }
        if !exists(helper(m)) { return m == .aot ? "This build has no ahead-of-time kernel (see docs/CLEVERBOX_4MODE.md)." : "This build has no \(m.title) helper." }
        if m == .hv, !exists(native.appendingPathComponent("Image")) { return "Run desktop/hv/build_guest.sh to build the native kernel." }
        if m != .hv, !exists(kernel) { return "This build has no Linux kernel (UNKERNEL_WASM)." }
        if g == .omarchy, !exists(omarchy) { return "Run tools/build_omarchy_rootfs.sh to build the Omarchy image." }
        return nil
    }
}

/// Memory that a helper draws pictures in: desktop/cleverbox_frames.h.
final class Region {
    static let pixels = 16384, slot = 32 << 20, bytes = 16384 + 3 * (32 << 20)
    let base: UnsafeMutableRawPointer
    init?(_ fd: Int32) {
        guard ftruncate(fd, off_t(Self.bytes)) == 0, let p = mmap(nil, Self.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), p != MAP_FAILED else { return nil }
        base = p
    }
    deinit { munmap(base, Self.bytes) }
    private func word(_ at: Int) -> UInt32 { base.load(fromByteOffset: at, as: UInt32.self) }
    var frame: UInt64 { base.load(fromByteOffset: 16, as: UInt64.self) }
    var width: Int { Int(word(4)) }
    struct Picture { var at: Int, w: UInt32, h: UInt32, stride: UInt32 }
    /// The newest whole picture. The helper leaves it alone until the next call says otherwise.
    func take() -> Picture? {
        guard word(4) != 0 else { return nil }
        var front = word(68)
        while true {
            base.storeBytes(of: front, toByteOffset: 72, as: UInt32.self)
            cb_barrier()
            let now = word(68)
            if now == front { break }
            front = now
        }
        guard front < 3 else { return nil }
        let o = 80 + 16 * Int(front)
        return Picture(at: Self.pixels + Int(front) * Self.slot, w: word(o), h: word(o + 4), stride: word(o + 8))
    }
    /// A small copy of the newest picture, for a workspace's card. Any thread.
    func thumbnail(_ width: Int) -> CGImage? {
        let front = Int(word(68)), o = 80 + 16 * front
        guard self.width > 0, front < 3 else { return nil }
        let w = Int(word(o)), h = Int(word(o + 4)), stride = Int(word(o + 8))
        guard w > 0, h > 0, stride * h <= Self.slot else { return nil }
        let height = max(1, width * h / w), src = (base + Self.pixels + front * Self.slot).assumingMemoryBound(to: UInt32.self)
        var out = [UInt32](repeating: 0, count: width * height)
        for y in 0..<height {
            for x in 0..<width {
                var r: UInt32 = 0, g: UInt32 = 0, b: UInt32 = 0     // 3 x 3 samples of each small pixel's area
                for k in 0..<9 {
                    let sx = min(w - 1, (x * 3 + k % 3) * w / (width * 3)), sy = min(h - 1, (y * 3 + k / 3) * h / (height * 3)), p = src[sy * stride / 4 + sx]
                    r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255
                }
                out[y * width + x] = 0xFF00_0000 | (r / 9) << 16 | (g / 9) << 8 | b / 9
            }
        }
        let data = out.withUnsafeBytes { Data($0) } as CFData
        return CGDataProvider(data: data).flatMap {
            CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4, space: CGColorSpaceCreateDeviceRGB(),
                    bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue), provider: $0, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        }
    }
}

final class Workspace: ObservableObject, Identifiable {
    enum Phase: Equatable { case off, compiling, booting, running, paused, failed(String) }
    let id: UUID
    @Published var spec: Spec { didSet { if spec != oldValue { changed?() } } }
    @Published private(set) var phase = Phase.off
    @Published private(set) var activity: String?           // a longer step that the user should know of
    @Published private(set) var engine: Mode                // what runs now; differs from spec.mode while AOT's desktop is prepared
    @Published private(set) var desktopUp = false
    @Published private(set) var bootMs: Double?
    @Published private(set) var compileMs: Double?
    @Published private(set) var desktopMs: Double?
    @Published private(set) var snapshotMs: Double?
    @Published private(set) var restoreMs: Double?
    @Published private(set) var switchMs: Double?
    @Published private(set) var pictureMs: Double?
    @Published private(set) var touchMs: Double?
    @Published private(set) var resumed = false
    @Published private(set) var hasSnapshot = false
    @Published private(set) var screen: (w: Int, h: Int) = (0, 0)
    @Published private(set) var rss = 0.0
    @Published private(set) var cores = 0.0
    @Published private(set) var fps = 0.0                   // pictures that the guest gave its display in the last second
    @Published private(set) var renderer: String?           // who draws for the guest: ANGLE's name of the Metal device, "" for its own CPUs
    @Published private(set) var execMaps: Int?              // executable mappings that are not signed files, as the helper's audit found them
    @Published private(set) var started: Date?
    @Published var preview: CGImage?
    let terminal = TerminalView(frame: NSRect(x: 0, y: 0, width: 800, height: 500))
    private(set) var region: Region?
    var changed: (() -> Void)?, pictureChanged: (() -> Void)?

    private var pid: pid_t = 0, tty: Int32 = -1, control: Int32 = -1, generation = 0
    private var line: [UInt8] = [], commands = 0, busy = false
    private var begun = 0.0, recent = "", kept: TerminalScreen?, boots = false
    private var answers: [Int: (Int, String) -> Void] = [:], outputs: [Int: String] = [:], requests = 1000
    private var afterSave: ((Bool) -> Void)?, handover = 0.0
    private var cpuTime: UInt64 = 0, cpuAt = 0.0, samples = 0, pictures: UInt64 = 0, picturesAt = 0.0
    private let writes = DispatchQueue(label: "console input")
    private(set) var inputs: UInt32 = 0
    /// A machine goes on at full speed while its window is covered: no App Nap for it.
    private var awake: NSObjectProtocol? { didSet { if let old = oldValue { ProcessInfo.processInfo.endActivity(old) } } }

    init(_ s: Spec) {
        (id, spec, engine) = (s.id, s, s.mode)
        terminal.onInput = { [weak self] in self?.input($0) }
        terminal.onResize = { [weak self] r, c in self?.send("size \(r) \(c)") }
    }

    // MARK: files

    var folder: URL { Files.home.appendingPathComponent("workspaces/" + id.uuidString) }
    /// The machine as it was left, one for each family of modes.
    func state(_ m: Mode) -> URL { folder.appendingPathComponent(m.family + (gpu ? "-gpu" : "") + ".snapshot") }
    /// The guest has a 3D GPU. A saved machine keeps the one it was started with.
    private var gpu: Bool { spec.guest == .omarchy && Files.renderer != nil }
    /// A started desktop that new workspaces of the same shape begin with.
    private func golden(_ m: Mode) -> URL {
        let a = (try? FileManager.default.attributesOfItem(atPath: Files.omarchy.path)) ?? [:]
        let stamp = Int((a[.modificationDate] as? Date)?.timeIntervalSince1970 ?? 0)
        return Files.home.appendingPathComponent("desktops/omarchy-\(stamp)-\(m.family)\(gpu ? "-gpu" : "")-\(spec.cpus)cpu-\(spec.memory(in: m))m.snapshot")
    }
    var savedBytes: Int64 {
        ((try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: [.totalFileAllocatedSizeKey])) ?? [])
            .reduce(0) { $0 + Int64((try? $1.resourceValues(forKeys: [.totalFileAllocatedSizeKey]))?.totalFileAllocatedSize ?? 0) }
    }
    func missing(_ m: Mode) -> String? { Files.missing(spec.guest, m, cpus: spec.cpus) }
    var touch: Bool { spec.guest == .android }
    var isLive: Bool { pid > 0 }
    var canSave: Bool { !touch }            // the phone's data disk is a copy that ends with its machine

    // MARK: life

    /// Start in the workspace's mode: from where it was left, from a prepared desktop, or from the kernel.
    func start(fresh: Bool = false) {
        guard pid == 0 else { return }
        if let why = missing(spec.mode) { phase = .failed(why); return }
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        if fresh { try? FileManager.default.removeItem(at: state(spec.mode)) }
        terminal.screen = TerminalScreen(rows: terminal.screen.rows, cols: terminal.screen.cols)
        var from: URL?
        if touch { from = Files.phone(spec.cpus).snapshot }
        else if !fresh, Files.exists(state(spec.mode)) { from = state(spec.mode) }
        else if !fresh || spec.mode == .aot, spec.guest == .omarchy, Files.exists(golden(spec.mode)) { from = golden(spec.mode) }
        if from == nil, spec.mode == .aot, spec.guest == .omarchy, missing(.sfi) == nil {
            // Interpreted, the desktop's first start takes many minutes. Another mode does it once.
            activity = "Preparing the desktop once with ARM64 SFI, then handing it to AOT"
            launch(.sfi, nil)
        } else { launch(spec.mode, from) }
    }

    private func launch(_ mode: Mode, _ from: URL?) {
        var master: Int32 = -1, slave: Int32 = -1, pair: [Int32] = [-1, -1], raw = termios()
        cfmakeraw(&raw)
        guard openpty(&master, &slave, nil, &raw, nil) == 0, socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { phase = .failed("no pseudo terminal"); return }
        var name = Array((NSTemporaryDirectory() + "cleverbox-fb.XXXXXX").utf8CString)
        let shm = mkstemp(&name)
        unlink(name)
        guard shm >= 0, let memory = Region(shm) else { phase = .failed("no shared memory"); return }
        for fd in [master, pair[0]] { _ = fcntl(fd, F_SETFD, FD_CLOEXEC) }
        let helper = Files.helper(mode).path
        var args = [helper, mode == .hv ? Files.native.appendingPathComponent("Image").path : touch ? Files.phone(spec.cpus).kernel.path : Files.kernel.path,
                    "--control", "3", "--shm", "4", "--mode", mode.rawValue, "--cpus", String(spec.cpus), "--mem", String(touch ? 2048 : spec.memory(in: mode)),
                    "--display", touch ? "1080x1920" : "\(spec.resolution.w)x\(spec.resolution.h)"]
        if mode == .hv { args += ["--initrd", Files.native.appendingPathComponent("initrd.cpio.gz").path] }
        if mode != .hv, !touch { args += ["--smp", "1"] }       // one kernel for every CPU count, so that modes can take over from each other
        if !touch { args += ["--net", spec.network ? "1" : "0"] }
        if spec.guest == .omarchy { args += ["--disk", Files.omarchy.path] }
        if touch {
            let p = Files.phone(spec.cpus)
            args += ["--disk", p.system.path, "--disk", p.data.path + ":cow", "--virgl", p.renderer.path]
        }
        if gpu, let r = Files.renderer { args += ["--virgl", r.path] }
        if let from { args += ["--restore", from.path] }

        var actions: posix_spawn_file_actions_t?, attr: posix_spawnattr_t?
        posix_spawn_file_actions_init(&actions)
        posix_spawnattr_init(&attr)
        posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_CLOEXEC_DEFAULT))
        for (a, b) in [(slave, 0), (slave, 1), (2, 2), (pair[1], 3), (shm, 4)] as [(Int32, Int32)] { posix_spawn_file_actions_adddup2(&actions, a, b) }
        var argv = args.map { strdup($0) } + [nil]
        let rc = posix_spawn(&pid, helper, &actions, &attr, &argv, environ)
        argv.forEach { free($0) }
        posix_spawn_file_actions_destroy(&actions)
        posix_spawnattr_destroy(&attr)
        for fd in [slave, pair[1], shm] { close(fd) }
        guard rc == 0 else { pid = 0; close(master); close(pair[0]); phase = .failed(String(cString: strerror(rc))); return }
        (tty, control, region, engine) = (master, pair[0], memory, mode)
        awake = ProcessInfo.processInfo.beginActivity(options: [.userInitiatedAllowingIdleSystemSleep, .latencyCritical], reason: "a virtual machine runs")
        generation += 1
        (bootMs, compileMs, desktopMs, snapshotMs, restoreMs, pictureMs, touchMs, execMaps) = (nil, nil, nil, nil, nil, nil, nil, nil)
        (resumed, hasSnapshot, desktopUp, recent, line, busy, inputs) = (from != nil, false, false, "", [], false, 0)
        (answers, outputs, cpuTime, cpuAt, boots) = ([:], [:], 0, 0, true)
        (fps, renderer, pictures, picturesAt, asked) = (0, nil, 0, 0, nil)
        phase = .compiling
        begun = CACurrentMediaTime()
        // Android's console is only a log: its terminal runs commands instead (see `input`).
        read(master, generation) { [weak self] in if self?.touch == false { self?.terminal.feed($0); self?.watch($0) } }
        var partial: [UInt8] = []
        read(pair[0], generation) { [weak self] bytes in
            partial += bytes
            while let nl = partial.firstIndex(of: 10) {
                let text = String(decoding: partial[..<nl], as: UTF8.self)
                partial.removeSubrange(...nl)
                self?.handle(text)
            }
        } ended: { [weak self] in self?.lost() }
        send("size \(terminal.screen.rows) \(terminal.screen.cols)")
        send("boot")        // waits in the socket while the kernel compiles
    }

    private func read(_ fd: Int32, _ g: Int, _ handler: @escaping ([UInt8]) -> Void, ended: (() -> Void)? = nil) {
        Thread.detachNewThread { [weak self] in
            var buf = [UInt8](repeating: 0, count: 65536)
            while true {
                let n = Darwin.read(fd, &buf, buf.count)
                if n < 0 && errno == EINTR { continue }
                if n <= 0 { break }
                let bytes = Array(buf[0..<n])
                DispatchQueue.main.async { if self?.generation == g { handler(bytes) } }
            }
            DispatchQueue.main.async { if self?.generation == g { ended?() } }
        }
    }

    /// Look for the text that says the desktop is up.
    private func watch(_ bytes: [UInt8]) {
        guard spec.guest == .omarchy, !desktopUp else { return }
        let text = "omarchy: desktop ready"
        recent += String(decoding: bytes, as: UTF8.self)
        guard recent.contains(text) else { recent = String(recent.suffix(text.count)); return }
        desktopUp = true
        desktopMs = (CACurrentMediaTime() - begun) * 1000
        recent = ""
        applyResolution()
        if engine != .hv, !Files.exists(golden(engine)) { settle(generation, frame: 0, quiet: 0, left: 60) }
        else if engine != spec.mode { hand(to: spec.mode) }
    }
    /// A new desktop draws its last pieces one by one. Keep it for later workspaces once the picture rests.
    private func settle(_ g: Int, frame: UInt64, quiet: Int, left: Int) {
        guard g == generation, isLive else { return }
        let now = region?.frame ?? 0, rests = now == frame ? quiet + 1 : 0
        if phase == .running, rests >= 4 || left <= 0, afterSave == nil {
            let file = golden(engine)
            try? FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
            save(to: file) { [weak self] ok in
                guard let self, self.engine != self.spec.mode else { return }
                if ok { self.end(); self.activity = nil; self.launch(self.spec.mode, file) } else { self.activity = nil }
            }
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self] in self?.settle(g, frame: now, quiet: rests, left: left - 1) }
    }

    private func handle(_ text: String) {
        let w = text.split(separator: " ").map(String.init), n = w.dropFirst().compactMap(Double.init)
        switch w.first {
        case "ready" where n.count >= 2:
            compileMs = n[0] + n[1]
            if phase == .compiling { phase = .booting }
        case "prompt" where n.count == 1:
            bootMs = n[0]
            begin()
            if spec.guest == .linux { send("snap") }        // Restore works from the start
        case "restore" where n.count == 1:
            restoreMs = n[0] / 1000
            hasSnapshot = true
            let first = boots
            begin()
            if !first, let k = kept {                       // the console goes back with the machine
                var s = k
                s.resize(rows: terminal.screen.rows, cols: terminal.screen.cols)
                terminal.screen = s
            } else if first, !touch { input([13]) }         // a fresh prompt below the empty screen
            if spec.guest == .omarchy { (desktopUp, asked) = (true, nil); applyResolution() }
            if handover > 0 { switchMs = (CACurrentMediaTime() - handover) * 1000; handover = 0 }
            if touch {
                (line, busy, commands) = ([], false, commands + 1)
                show((first ? "Android 17 on \(spec.cpus) CPUs. Lines typed here run as root." : "") + "\n# ")
            }
        case "snap" where n.count >= 1:
            if hasSnapshot || spec.guest != .linux { snapshotMs = n[0] / 1000 }
            hasSnapshot = true
            kept = terminal.screen
        case "saved": let done = afterSave; afterSave = nil; done?(true)
        case "fb" where n.count == 3:
            screen = (Int(n[0]), Int(n[1]))
            pictureChanged?()
        case "picture" where n.count == 1: pictureMs = n[0]
        case "touch" where n.count == 1: touchMs = n[0]
        case "input" where n.count == 1: inputs = UInt32(n[0])
        case "stats":
            let d = Dictionary(zip(stride(from: 1, to: w.count - 1, by: 2).map { w[$0] }, stride(from: 2, to: w.count, by: 2).map { w[$0] })) { a, _ in a }
            if let m = d["exec_maps"].flatMap(Int.init) { execMaps = m }
        case "renderer": renderer = w.count > 2 && w[1] == "3d" ? w[2...].joined(separator: " ") : ""
        case "out" where w.count == 3:
            guard let id = Int(w[1]), let d = Data(base64Encoded: w[2]) else { break }
            let s = String(decoding: d, as: UTF8.self)
            if answers[id] != nil { outputs[id, default: ""] += s } else if touch, id == commands { show(s) }
        case "done" where w.count >= 3:
            guard let id = Int(w[1]) else { break }
            if let f = answers.removeValue(forKey: id) { f(Int(w[2]) ?? -1, outputs.removeValue(forKey: id) ?? "") }
            else if touch, id == commands {
                if w.count > 3 { show(w[3...].joined(separator: " ") + "\n") }
                busy = false
                show("# ")
            }
        case "exit":
            end()
            activity = nil
            try? FileManager.default.removeItem(at: state(spec.mode))   // it was shut down: the next start is a boot
            phase = .off
        case "error":
            log("\(spec.name) (\(engine.rawValue)): \(text)")
            if let done = afterSave { afterSave = nil; done(false) }
            if text.hasPrefix("error cannot restore"), !touch {
                // of an older kernel or disk image: start from the kernel instead
                let m = spec.mode, g = golden(m), s = state(m)
                end()
                if Files.exists(s) { try? FileManager.default.removeItem(at: s) } else { try? FileManager.default.removeItem(at: g) }
                start()
            } else if !isRunning { end(); activity = nil; phase = .failed(text.replacingOccurrences(of: "error ", with: "")) }
        default: break
        }
    }
    private func begin() {
        boots = false
        started = started ?? Date()
        if phase != .paused { phase = .running }
        sample()
    }
    private var isRunning: Bool { phase == .running || phase == .paused }

    /// The helper's socket closed without a word.
    private func lost() {
        let was = phase
        end()
        activity = nil
        phase = was == .off ? .off : .failed("The machine stopped unexpectedly. Its last state can be started again.")
    }

    /// End the helper at once.
    private func end() {
        guard pid > 0 else { return }
        kill(pid, SIGKILL)
        waitpid(pid, nil, 0)
        if control >= 0 { close(control) }
        if tty >= 0 { let fd = tty; writes.async { close(fd) } }
        (pid, control, tty, awake, inputs) = (0, -1, -1, nil, 0)
        generation += 1
        (rss, cores, fps, started, desktopUp, execMaps, afterSave) = (0, 0, 0, nil, false, nil, nil)
        phase = .off
    }

    private func save(to file: URL, _ done: @escaping (Bool) -> Void) {
        resume()
        afterSave = done
        send("save " + file.path)
    }

    /// Write the running machine into another workspace's file. It goes on afterwards.
    func export(to file: URL, _ done: @escaping (Bool) -> Void) {
        guard phase == .running, canSave, activity == nil, afterSave == nil else { done(false); return }
        activity = "Cloning"
        save(to: file) { [weak self] ok in self?.activity = nil; done(ok) }
        guardSave()
    }

    /// Stop and keep the machine as it is: the next start goes on from here.
    func stop(then: (() -> Void)? = nil) {
        guard isRunning, canSave, activity == nil else { discard(); then?(); return }
        activity = "Saving"
        save(to: state(engine)) { [weak self] _ in
            self?.end()
            self?.activity = nil
            then?()
        }
        guardSave()
    }
    /// A guest that cannot come to rest must not keep the app waiting.
    private func guardSave() {
        let g = generation
        DispatchQueue.main.asyncAfter(deadline: .now() + 25) { [weak self] in
            guard let self, self.generation == g, let done = self.afterSave else { return }
            self.afterSave = nil
            done(false)
        }
    }
    func discard() { end(); activity = nil; screen = (0, 0); pictureChanged?() }
    func restart() { discard(); start(fresh: true) }

    /// Another execution mode. A running machine moves with everything in it when the kernel is the same.
    func setMode(_ m: Mode) {
        guard m != spec.mode, missing(m) == nil, activity == nil else { return }
        guard isRunning, canSave else {
            let live = isLive
            if live { discard() }
            spec.mode = m
            engine = m
            if live { start() }
            return
        }
        hand(to: m)
    }
    private func hand(to m: Mode) {
        activity = engine.family == m.family ? "Moving to \(m.title)" : "Switching to \(m.title)"
        handover = CACurrentMediaTime()
        let same = engine.family == m.family, file = state(engine)
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        save(to: file) { [weak self] ok in
            guard let self else { return }
            guard ok else { self.activity = nil; self.handover = 0; return }    // it goes on in the old mode
            let old = self.kept ?? self.terminal.screen
            self.end()
            self.activity = nil
            self.spec.mode = m
            if same { self.launch(m, file); self.terminal.screen = old } else { self.handover = 0; self.start() }
        }
        guardSave()
    }

    func pause() { if phase == .running, activity == nil, afterSave == nil, pid > 0 { kill(pid, SIGSTOP); phase = .paused; cores = 0; fps = 0 } }
    func resume() { if phase == .paused, pid > 0 { kill(pid, SIGCONT); phase = .running; cpuAt = 0; picturesAt = 0 } }
    func snapshot() { if phase == .running, afterSave == nil { send("snap") } }
    func restore() { if phase == .running, hasSnapshot, afterSave == nil { send("restore") } }
    /// On quitting: no goodbye for the guest.
    func shutdown() { end() }

    // MARK: devices

    func event(_ device: Int, _ type: Int, _ code: Int, _ value: Int) { if phase == .running { send("ev \(device) \(type) \(code) \(value)") } }
    /// A key of the guest's keyboard, pressed and released.
    func press(_ code: Int) { for down in [1, 0] { event(0, 1, code, down); event(0, 0, 0, 0) } }

    func input(_ bytes: [UInt8]) {
        guard phase == .running || phase == .booting else { return }
        if touch { bytes.forEach(edit); return }
        let fd = tty
        writes.async {
            var at = 0
            while at < bytes.count {
                let n = bytes.withUnsafeBytes { write(fd, $0.baseAddress! + at, bytes.count - at) }
                if n < 0 && errno != EINTR { return }
                at += max(0, n)
            }
        }
    }
    private func show(_ s: String) { terminal.feed(Array(s.replacingOccurrences(of: "\n", with: "\r\n").utf8)) }
    /// The line editor of the Android shell. Each line is a shell of its own.
    private func edit(_ b: UInt8) {
        switch b {
        case 13, 10:
            let text = String(decoding: line, as: UTF8.self)
            line = []
            show("\n")
            if busy { return }
            if text.trimmingCharacters(in: .whitespaces).isEmpty { show("# "); return }
            commands += 1
            busy = true
            send("exec \(commands) \(text)")
        case 3: line = []; commands += 1; busy = false; show("^C\n# ")     // its output is no longer shown
        case 8, 127:
            while let c = line.popLast(), c & 0xc0 == 0x80 {}
            show("\r\u{1b}[K# " + String(decoding: line, as: UTF8.self))
        case 32...: line.append(b); terminal.feed([b])
        default: break
        }
    }

    /// Run a command in the guest as root, beside the console: status and output.
    /// Right after a boot the guest's command service may not listen yet: try again for a moment.
    func run(_ cmd: String, tries: Int = 20, _ done: ((Int, String) -> Void)? = nil) {
        guard phase == .running, !cmd.contains("\n") else { done?(-1, ""); return }
        requests += 1
        let g = generation
        answers[requests] = { [weak self] code, s in
            guard code == 255, s.isEmpty, tries > 0, let self, self.generation == g, self.started.map({ -$0.timeIntervalSinceNow < 5 }) ?? false else { done?(code, s); return }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { if self.generation == g { self.run(cmd, tries: tries - 1, done) } else { done?(-1, "") } }
        }
        send("exec \(requests) \(cmd)")
    }
    private static let desk = "/usr/lib/omarchy-vm/desk "
    /// Put text on the guest's clipboard.
    func copyIn(_ text: String, _ done: @escaping () -> Void) {
        guard spec.guest == .omarchy, desktopUp, text.utf8.count < 40_000 else { done(); return }
        run("echo \(Data(text.utf8).base64EncodedString()) | base64 -d | \(Self.desk)sh -c 'wl-copy >/dev/null 2>&1'") { _, _ in done() }
    }
    func copyOut(_ done: @escaping (String) -> Void) {
        guard spec.guest == .omarchy, desktopUp else { return }
        run("timeout 3 \(Self.desk)wl-paste -n -t text/plain | head -c 1000000") { code, s in if code == 0, !s.isEmpty { done(s) } }
    }

    /// Give the guest's display its size. Hyprland keeps a mode until it is told otherwise.
    /// `view` is the size in points of the view that shows it.
    func applyResolution(_ view: CGSize? = nil) {
        if let view {
            guard view != fitting else { return }
            fitting = view
            guard spec.fit else { return }
            resizing?.cancel()          // while the window's edge is dragged, its picture is stretched
            let work = DispatchWorkItem { [weak self] in self?.applyResolution() }
            resizing = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.2, execute: work)
            return
        }
        guard phase == .running, spec.guest == .omarchy, desktopUp else { return }
        var r = spec.resolution
        if spec.fit, let v = fitting, v.width >= 480, v.height >= 320 {
            let k = Double(NSScreen.main?.backingScaleFactor ?? 2), w = Double(v.width) * k, h = Double(v.height) * k
            let fits = min(1, 3840 / w, 2160 / h)       // a picture has 32 MiB at most
            r = Resolution(w: Int(w * fits) & ~1, h: Int(h * fits) & ~1, scale: max(1, Int(k)))
        }
        let want = Display(resolution: r, rate: Resolution.rate)
        guard asked != want else { return }
        if want != wanted { (wanted, asks) = (want, 0) }
        (asked, askedAt, asks) = (want, CACurrentMediaTime(), asks + 1)
        send("display \(r.w) \(r.h)")
        let g = generation
        run("\(Self.desk)hyprctl eval 'hl.monitor({ output = \"\", mode = \"\(r.w)x\(r.h)@\(want.rate)\", position = \"auto\", scale = \(r.scale) })'") { [weak self] code, s in
            guard let self, self.generation == g, code != 0 else { return }
            log("\(self.spec.name): the display's mode was refused: \(s)")
            if self.asked == want { self.asked = nil }
        }
    }
    private struct Display: Equatable { var resolution: Resolution, rate: Int }
    private var fitting: CGSize?, asked: Display?, wanted: Display?, askedAt = 0.0, asks = 0, resizing: DispatchWorkItem?
    /// While it starts, Hyprland reads its configuration once more and takes its old mode back: ask again.
    private func keepResolution() {
        guard let a = asked, asks < 10, CACurrentMediaTime() > askedAt + 1.5, screen.w > 0, screen.w != a.resolution.w || screen.h != a.resolution.h else { return }
        asked = nil
        applyResolution()
    }

    private func send(_ s: String) {
        guard control >= 0 else { return }
        let b = Array((s + "\n").utf8)
        var at = 0
        while at < b.count {
            let n = b.withUnsafeBytes { write(control, $0.baseAddress! + at, b.count - at) }
            if n < 0 && errno != EINTR { return }
            at += max(0, n)
        }
    }

    /// Once a second: memory, processor time, and the helper's own audit of its memory.
    func sample() {
        guard pid > 0, phase == .running || phase == .booting || phase == .compiling else { return }
        var info = proc_taskinfo()
        let size = Int32(MemoryLayout<proc_taskinfo>.size)
        guard proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, size) == size else { return }
        rss = Double(info.pti_resident_size) / 1_048_576
        let now = CACurrentMediaTime(), total = info.pti_total_user + info.pti_total_system
        if cpuAt > 0, now > cpuAt + 0.2, total >= cpuTime { cores = Double(total - cpuTime) * Self.tick / 1e9 / (now - cpuAt) }
        if cpuAt == 0 || now > cpuAt + 0.2 { (cpuTime, cpuAt) = (total, now) }
        if let r = region {
            let n = r.frame
            if picturesAt > 0, now > picturesAt + 0.2 { fps = n >= pictures ? Double(n - pictures) / (now - picturesAt) : 0 }
            if picturesAt == 0 || now > picturesAt + 0.2 { (pictures, picturesAt) = (n, now) }
        }
        keepResolution()
        samples += 1
        if phase == .running, samples % 2 == 1 || execMaps == nil { send("stats") }
        if phase == .running, let r = region, samples % 2 == 0 || preview == nil {
            DispatchQueue.global(qos: .utility).async { [weak self] in
                let image = r.thumbnail(232)
                DispatchQueue.main.async { if let image { self?.preview = image } }
            }
        }
    }
    private static let tick: Double = { var t = mach_timebase_info(); mach_timebase_info(&t); return Double(t.numer) / Double(t.denom) }()
}
