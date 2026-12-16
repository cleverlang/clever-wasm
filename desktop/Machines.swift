// The two sandboxes behind the window: the Linux helper process and the WebGPU guest.
import AppKit
import QuartzCore

let framebufferOffset = 16384, framebufferBytes = 16384 + (32 << 20)

func log(_ s: String) { FileHandle.standardError.write(Data((s + "\n").utf8)) }

private extension Array {
    func appending(_ e: Element?) -> [Element] { e.map { self + [$0] } ?? self }
}

/// A machine the app can start: what it is made of, and when it has finished starting.
struct Preset: Identifiable, Equatable {
    let id: String, name: String, detail: String
    var cpus = 1, memory = 256, display = "640x480"
    var disk: URL?                  // the root file system; nil: the kernel's own
    var ready: String?              // console text that says the desktop is up
    var saved: URL?                 // the started machine, kept between launches
    var missing = ""                // what to do when the disk does not exist
    var android: Android?

    /// A phone of wasmdroid: its own kernel, a 3D renderer, a data disk, and a snapshot to resume.
    struct Android: Equatable { let kernel: URL, renderer: URL, data: URL, snapshot: URL }

    static let cache = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".cache/clever-wasm")
    static let linux = Preset(id: "linux", name: "Linux 7.3.8", detail: "1 CPU, 256 MiB")
    static let omarchy: Preset = {
        let n = min(8, max(2, ProcessInfo.processInfo.activeProcessorCount - 2))
        let disk = ProcessInfo.processInfo.environment["OMARCHY_IMAGE"].map { URL(fileURLWithPath: $0) } ?? cache.appendingPathComponent("omarchy/omarchy-arm64.erofs")
        return Preset(id: "omarchy", name: "Omarchy ARM64 (SMP)", detail: "\(n) CPUs, 3 GiB", cpus: n, memory: 3072, display: "1280x800", disk: disk,
                      ready: "omarchy: desktop ready", saved: disk.deletingPathExtension().appendingPathExtension("\(n)cpu.snapshot"),
                      missing: "Run tools/build_omarchy_rootfs.sh to make the Omarchy disk image.")
    }()
    static func android(_ n: Int) -> Preset {
        let env = ProcessInfo.processInfo.environment["WASMDROID_CACHE"]
        let dir = env.map { URL(fileURLWithPath: $0) } ?? cache.appendingPathComponent("wasmdroid"), page = dir.appendingPathComponent("page")
        let assets = page.appendingPathComponent("assets")
        let virgl = (try? FileManager.default.contentsOfDirectory(atPath: assets.path))?.first { $0.hasPrefix("virgl-") && !$0.contains(".") } ?? "virgl"
        return Preset(id: "android\(n)", name: "Android 17 (wasmdroid SMP)", detail: "\(n) CPUs, 2 GiB", cpus: n, memory: 2048, display: "1080x1920",
                      disk: dir.appendingPathComponent("android.img"), missing: "Run tools/fetch_wasmdroid.sh to download the phone.",
                      android: Android(kernel: page.appendingPathComponent("_android/unkernel.wasm"), renderer: assets.appendingPathComponent(virgl + "/virgl.wasm"),
                                       data: dir.appendingPathComponent("data-1080-\(n).img"), snapshot: dir.appendingPathComponent("phone-1080-\(n).snap")))
    }
    static let all = [linux, omarchy, android(4), android(8)]
    var available: Bool {
        (android.map { [$0.kernel, $0.renderer, $0.data, $0.snapshot] } ?? []).appending(disk).allSatisfy { FileManager.default.isReadableFile(atPath: $0.path) }
    }
}

/// `cleverbox-linux` on a pseudo terminal, driven over a control socket (protocol: cleverbox_linux.c).
final class LinuxMachine: ObservableObject {
    enum Phase: Equatable { case missing, compiling, ready, booting, running, stopped(String) }
    @Published var phase = Phase.compiling
    @Published var bootMs: Double?
    @Published var compileMs: Double?
    @Published var snapshotMs: Double?
    @Published var restoreMs: Double?
    @Published var native = ""
    @Published var rssMiB = 0.0
    @Published var hasSnapshot = false
    @Published var mode: (w: UInt32, h: UInt32, stride: UInt32) = (0, 0, 0)
    @Published var inputMask: UInt32 = 0
    @Published var preset = Preset.linux
    @Published var desktopMs: Double?       // boot to a finished desktop
    @Published var resumed = false          // started from the saved desktop
    @Published var pictureMs: Double?       // from the last restore to its first picture (3D machines)
    @Published var touchMs: Double?         // from a finger going down to the next picture
    var touch: Bool { preset.android != nil }
    var onOutput: (([UInt8]) -> Void)?
    var onSnapshot: (() -> Void)?, onRestore: (() -> Void)?
    private(set) var shared: UnsafeMutableRawPointer?
    private var pid: pid_t = 0, tty: Int32 = -1, control: Int32 = -1, generation = 0
    private var rows = 24, cols = 80, checkpoints = 0, started = 0.0, recent = "", useSaved = true
    private var line: [UInt8] = [], commands = 0, busy = false
    private let writes = DispatchQueue(label: "console input")
    /// A machine goes on at full speed while its window is covered: no App Nap for it.
    private var activity: NSObjectProtocol? {
        didSet { if let old = oldValue { ProcessInfo.processInfo.endActivity(old) } }
    }

    /// Start the helper. It compiles the kernel right away and then waits for `boot`.
    func prepare() {
        let res = Bundle.main.resourceURL!, kernel = (preset.android?.kernel ?? res.appendingPathComponent("unkernel.wasm")).path
        let helper = Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/cleverbox-linux").path
        guard preset.available else { phase = .stopped(preset.missing); return }
        guard FileManager.default.isReadableFile(atPath: kernel) else { phase = .missing; return }
        var master: Int32 = -1, slave: Int32 = -1, pair: [Int32] = [-1, -1], raw = termios()
        cfmakeraw(&raw)
        guard openpty(&master, &slave, nil, &raw, nil) == 0, socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { phase = .stopped("no pseudo terminal"); return }
        var name = Array((NSTemporaryDirectory() + "cleverbox-fb.XXXXXX").utf8CString)
        let shm = mkstemp(&name)
        unlink(name)
        ftruncate(shm, off_t(framebufferBytes))
        if let old = shared { munmap(old, framebufferBytes) }
        shared = mmap(nil, framebufferBytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0)
        for fd in [master, pair[0]] { _ = fcntl(fd, F_SETFD, FD_CLOEXEC) }

        var actions: posix_spawn_file_actions_t?, attr: posix_spawnattr_t?
        posix_spawn_file_actions_init(&actions)
        posix_spawnattr_init(&attr)
        posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_CLOEXEC_DEFAULT))
        for (from, to) in [(slave, 0), (slave, 1), (2, 2), (pair[1], 3), (shm, 4)] as [(Int32, Int32)] { posix_spawn_file_actions_adddup2(&actions, from, to) }
        var args = [helper, kernel, "--control", "3", "--shm", "4", "--cpus", String(preset.cpus), "--mem", String(preset.memory), "--display", preset.display]
        if let disk = preset.disk { args += ["--disk", disk.path] }
        resumed = false
        if let a = preset.android {
            args += ["--disk", a.data.path + ":cow", "--virgl", a.renderer.path, "--restore", a.snapshot.path]
            resumed = true
        } else if useSaved, let file = preset.saved, FileManager.default.fileExists(atPath: file.path) { args += ["--restore", file.path]; resumed = true }
        var argv = args.map { strdup($0) } + [nil]
        let rc = posix_spawn(&pid, helper, &actions, &attr, &argv, environ)
        argv.forEach { free($0) }
        posix_spawn_file_actions_destroy(&actions)
        posix_spawnattr_destroy(&attr)
        for fd in [slave, pair[1], shm] { close(fd) }
        guard rc == 0 else { close(master); close(pair[0]); phase = .stopped(String(cString: strerror(rc))); return }
        (tty, control) = (master, pair[0])
        activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiatedAllowingIdleSystemSleep, .latencyCritical], reason: "a virtual machine runs")
        generation += 1
        phase = .compiling
        (bootMs, snapshotMs, restoreMs, hasSnapshot, checkpoints) = (nil, nil, nil, false, 0)
        (desktopMs, recent, pictureMs, touchMs) = (nil, "", nil, nil)
        (line, busy) = ([], false)
        // Android's console is only a log: its terminal runs commands instead (see `input`).
        read(master, generation) { [weak self] in if self?.touch == false { self?.onOutput?($0); self?.watch($0) } }
        var partial: [UInt8] = []
        read(pair[0], generation) { [weak self] bytes in
            partial += bytes
            while let nl = partial.firstIndex(of: 10) {
                self?.handle(String(decoding: partial[..<nl], as: UTF8.self))
                partial.removeSubrange(...nl)
            }
        }
        send("size \(rows) \(cols)")
    }

    private func read(_ fd: Int32, _ g: Int, _ handler: @escaping ([UInt8]) -> Void) {
        Thread.detachNewThread { [weak self] in
            var buf = [UInt8](repeating: 0, count: 65536)
            while true {
                let n = Darwin.read(fd, &buf, buf.count)
                if n < 0 && errno == EINTR { continue }
                if n <= 0 { break }
                let bytes = Array(buf[0..<n])
                DispatchQueue.main.async { if self?.generation == g { handler(bytes) } }
            }
        }
    }

    /// Look for the text that says the desktop is up; then keep the machine for the next launch.
    private func watch(_ bytes: [UInt8]) {
        guard let text = preset.ready, desktopMs == nil, !resumed else { return }
        recent += String(decoding: bytes, as: UTF8.self)
        guard recent.contains(text) else { recent = String(recent.suffix(text.count)); return }
        desktopMs = (CACurrentMediaTime() - started) * 1000
        recent = ""
        settle(generation, frame: 0, quiet: 0, left: 60)
    }
    /// A new desktop draws its last pieces one by one. Save it once the picture rests for 4 s.
    private func settle(_ g: Int, frame: UInt64, quiet: Int, left: Int) {
        guard g == generation, phase == .running else { return }
        let now = shared?.load(fromByteOffset: 16, as: UInt64.self) ?? 0, rests = now == frame ? quiet + 1 : 0
        if rests >= 4 || left == 0 {
            if let file = preset.saved { send("save " + file.path) } else { snapshot() }
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self] in self?.settle(g, frame: now, quiet: rests, left: left - 1) }
    }

    private func handle(_ line: String) {
        let w = line.split(separator: " ").map(String.init), n = w.dropFirst().compactMap(Double.init)
        switch w.first {
        case "ready" where n.count >= 4:
            compileMs = n[0] + n[1]
            native = "\(Int(n[2]))/\(Int(n[3]))"
            if phase == .compiling { phase = .ready }       // or it was already told to boot
        case "prompt" where n.count == 1:
            bootMs = n[0]
            phase = .running
            if preset.ready == nil { snapshot() }   // a boot checkpoint: Restore works from the start
        case "snap" where n.count >= 1:
            checkpoints += 1
            if checkpoints > 1 || touch { snapshotMs = n[0] / 1000 }
            hasSnapshot = true
            onSnapshot?()
        case "restore" where n.count == 1:
            restoreMs = n[0] / 1000
            hasSnapshot = true
            let fresh = phase == .booting
            if fresh { phase = .running; onSnapshot?() } else { onRestore?() }
            if touch {
                (self.line, busy, commands) = ([], false, commands + 1)
                show((fresh ? "Android 17 on \(preset.cpus) CPUs. Lines typed here run as root." : "") + "\n# ")
            }
        case "fb" where n.count == 3: mode = (UInt32(n[0]), UInt32(n[1]), UInt32(n[2]))
        case "picture" where n.count == 1: pictureMs = n[0]
        case "touch" where n.count == 1: touchMs = n[0]
        case "out" where w.count == 3 && Int(w[1]) == commands: Data(base64Encoded: w[2]).map { show(String(decoding: $0, as: UTF8.self)) }
        case "done" where w.count >= 3 && Int(w[1]) == commands:
            if w.count > 3 { show(w[3...].joined(separator: " ") + "\n") }
            busy = false
            show("# ")
        case "input" where n.count == 1: inputMask = UInt32(n[0])
        case "exit":
            waitpid(pid, nil, 0)
            close(control)
            (pid, control, activity) = (0, -1, nil)
            generation += 1
            mode = (0, 0, 0)
            phase = .stopped("powered off")
        case "error":
            log("linux: \(line)")
            if resumed, line.hasPrefix("error cannot restore"), let file = preset.saved {
                // of an older kernel or disk image: start normally, and save again
                try? FileManager.default.removeItem(at: file)
                let boot = phase == .booting
                stop()
                prepare()
                if boot { self.boot() }
            } else if touch, line.hasPrefix("error cannot restore") {
                phase = .stopped("The phone belongs to another version. Run tools/fetch_wasmdroid.sh.")
            } else if phase == .compiling { phase = .stopped(line) }
        default: break
        }
    }

    /// End the helper, whatever it does.
    private func stop() {
        guard pid > 0 else { return }
        kill(pid, SIGKILL)
        waitpid(pid, nil, 0)
        if control >= 0 { close(control) }
        (pid, control, activity) = (0, -1, nil)
        generation += 1
        mode = (0, 0, 0)
        inputMask = 0
        phase = .stopped("off")
    }
    /// Switch to another machine, or start this one again. `fresh`: not from its saved desktop.
    func start(_ p: Preset, fresh: Bool = false) {
        stop()
        preset = p
        useSaved = !fresh
        prepare()
        boot()
    }

    func boot() {
        if case .stopped = phase { prepare() }
        guard phase == .ready || phase == .compiling else { return }
        started = CACurrentMediaTime()
        send("boot")                            // queued by the helper while it still compiles
        phase = .booting
    }
    func snapshot() { if phase == .running { send("snap") } }
    func restore() { if phase == .running, hasSnapshot { send("restore") } }
    func event(_ device: Int, _ type: Int, _ code: Int, _ value: Int) { send("ev \(device) \(type) \(code) \(value)") }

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
    private func show(_ s: String) { onOutput?(Array(s.replacingOccurrences(of: "\n", with: "\r\n").utf8)) }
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
        case 32...: line.append(b); onOutput?([b])
        default: break
        }
    }
    /// A key of the guest's keyboard device, pressed and released.
    func press(_ code: Int) { for down in [1, 0] { event(0, 1, code, down); event(0, 0, 0, 0) } }
    func resize(_ r: Int, _ c: Int) { (rows, cols) = (r, c); send("size \(r) \(c)") }

    private func send(_ s: String) {
        guard control >= 0 else { return }
        let b = Array((s + "\n").utf8)
        if case .stopped = phase { return }
        _ = write(control, b, b.count)
    }

    func sampleMemory() {
        var info = proc_taskinfo()
        let size = Int32(MemoryLayout<proc_taskinfo>.size)
        if pid > 0, proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, size) == size { rssMiB = Double(info.pti_resident_size) / 1_048_576 }
    }
    func shutdown() { if pid > 0 { send("quit"); kill(pid, SIGTERM) } }
}

/// Renders into the CAMetalLayer from its own thread: either the WebGPU demo guest (Wasm in the JIT,
/// one export call per display refresh) or the Linux framebuffer.
final class Viewport: ObservableObject {
    enum Source { case off, demo, framebuffer }
    @Published var source = Source.off { didSet { lock.withLock { want = source } } }
    @Published var fps = 0.0
    @Published var gpuMs = 0.0
    @Published var frames: UInt64 = 0
    @Published var device = ""
    @Published var guest = ""
    @Published var failure = ""
    let layer = CAMetalLayer()
    private let lock = NSLock()
    private var want = Source.off, size = (w: UInt32(1280), h: UInt32(720)), region: UnsafeMutableRawPointer?, running = true
    private var mode: (w: UInt32, h: UInt32, stride: UInt32) = (0, 0, 0)

    func resize(_ w: UInt32, _ h: UInt32) { lock.withLock { size = (w, h) } }
    func framebuffer(_ p: UnsafeMutableRawPointer?, _ m: (w: UInt32, h: UInt32, stride: UInt32)) { lock.withLock { region = p; mode = m } }
    func start() {
        let t = Thread { [self] in loop() }
        t.qualityOfService = .userInteractive
        t.stackSize = 8 << 20
        t.start()
    }
    func stop() { lock.withLock { running = false } }

    private struct Demo { var gpu: OpaquePointer, module: OpaquePointer, start: Double }
    private struct Screen { var gpu: OpaquePointer, screen: OpaquePointer, region: UnsafeMutableRawPointer }

    private func fail(_ s: String) { log(s); DispatchQueue.main.async { self.failure = s } }

    private func openDemo() -> Demo? {
        guard let url = Bundle.main.url(forResource: "demo_shader", withExtension: "wasm"), let wasm = try? Data(contentsOf: url),
              let gpu = cb_gpu_create(512 << 20) else { fail("no Metal device, or demo_shader.wasm is missing"); return nil }
        ms_set_layer(cb_gpu_shim(gpu), Unmanaged.passUnretained(layer).toOpaque())
        var err = [CChar](repeating: 0, count: 512), result: UInt64 = 0
        guard let m = wasm.withUnsafeBytes({ cb_module_open($0.baseAddress!.assumingMemoryBound(to: UInt8.self), wasm.count, gpu, &err, 512) }) else {
            fail(String(cString: err)); cb_gpu_free(gpu); return nil
        }
        let trap = cb_module_call(m, "demo_init", nil, 0, &result)
        guard trap == 0, result == 0 else { fail("demo_init: trap \(trap), error \(result)"); cb_module_free(m); cb_gpu_free(gpu); return nil }
        var i = CbModuleInfo()
        cb_module_info(m, &i)
        let name = String(cString: ms_device_name(cb_gpu_shim(gpu)))
        let text = String(format: "%d/%d functions native, JIT %.1f ms", i.native, i.functions, i.jit_ms)
        DispatchQueue.main.async { self.device = name; self.guest = text; self.failure = "" }
        return Demo(gpu: gpu, module: m, start: CACurrentMediaTime())
    }

    private func openScreen(_ p: UnsafeMutableRawPointer) -> Screen? {
        guard let gpu = cb_gpu_create(64 << 20) else { return nil }
        ms_set_layer(cb_gpu_shim(gpu), Unmanaged.passUnretained(layer).toOpaque())
        guard let s = cb_screen_create(gpu, p + framebufferOffset, UInt64(framebufferBytes - framebufferOffset)) else { cb_gpu_free(gpu); fail("framebuffer setup failed"); return nil }
        return Screen(gpu: gpu, screen: s, region: p)
    }

    private func loop() {
        var demo: Demo?, screen: Screen?, lastReport = 0.0, current = Source.off
        while lock.withLock({ running }) {
            let (w, s, r, m) = lock.withLock { (want, size, region, mode) }
            if w != current {
                current = w
                let shim = w == .demo ? demo.map { cb_gpu_shim($0.gpu) } : screen.map { cb_gpu_shim($0.gpu) }
                if let shim { ms_set_layer(shim, Unmanaged.passUnretained(layer).toOpaque()) }
            }
            var drew = false, gpu: OpaquePointer?
            autoreleasepool {
                switch w {
                case .off: break
                case .demo:
                    if demo == nil { demo = openDemo() }
                    guard let d = demo else { break }
                    gpu = d.gpu
                    ms_surface_size(cb_gpu_shim(d.gpu), s.w, s.h)
                    var t = UInt64(Float(CACurrentMediaTime() - d.start).bitPattern), result: UInt64 = 0
                    let trap = cb_module_call(d.module, "demo_frame", &t, 1, &result)
                    if trap != 0 { fail("demo_frame trapped: \(trap)"); DispatchQueue.main.sync { self.source = .off } }
                    drew = trap == 0 && result == 0
                case .framebuffer:
                    guard let r, m.w > 0 else { break }
                    if let old = screen, old.region != r { cb_screen_free(old.screen); cb_gpu_free(old.gpu); screen = nil }
                    if screen == nil { screen = openScreen(r) }
                    guard let f = screen else { break }
                    gpu = f.gpu
                    ms_surface_size(cb_gpu_shim(f.gpu), s.w, s.h)
                    drew = cb_screen_draw(f.screen, m.w, m.h, m.stride) == 0
                }
            }
            let now = CACurrentMediaTime()
            if now - lastReport > 0.25 {
                lastReport = now
                var st = MsStats()
                if let gpu { ms_stats(cb_gpu_shim(gpu), &st) }
                DispatchQueue.main.async { (self.fps, self.gpuMs, self.frames) = (st.fps, st.gpu_ms, st.presented) }
            }
            if !drew { usleep(w == .off ? 50_000 : 8_000) }      // nothing to show, or the window is hidden
        }
        if let d = demo { cb_module_free(d.module); cb_gpu_free(d.gpu) }
        if let f = screen { cb_screen_free(f.screen); cb_gpu_free(f.gpu) }
    }
}
