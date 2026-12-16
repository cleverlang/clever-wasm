#!/usr/bin/env python3
"""End-to-end test of the CleverBox WebGPU engine on the real GPU.

A real Wasm module (desktop/guest/gpu_test.c) runs in the cleverWASM ARM64 JIT and calls `wgpu_*`
imports. Every call goes through src/webgpu_state.clvr (validation) and src/webgpu_wgsl_msl.clvr
(WGSL to MSL) and executes on Metal. Expected values are computed here, independently.

    python3 desktop/test_webgpu_metal.py          builds what it needs into out/cleverbox
    NAGA_TESTS=.../wgpu/naga/tests python3 ...    also compiles all of Naga's test shaders
"""
import ctypes as C
import hashlib
import math
import os
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.environ.get("CLEVERBOX_OUT", os.path.join(ROOT, "out", "cleverbox"))
GE_HANDLE, GE_FULL, GE_RANGE, GE_ALIGN, GE_USAGE, GE_LIMIT = 2, 3, 4, 5, 6, 7
GE_SHADER, GE_LAYOUT, GE_BINDING, GE_PASS, WGSL_SYNTAX = 8, 9, 10, 11, 106

# Error each attack of gpu_test.c must be refused with, in order.
ATTACKS = [
    ("map past linear memory", GE_RANGE), ("map straddling the end", GE_RANGE), ("map with ptr + len wrap", GE_LIMIT),
    ("map off a host page", GE_ALIGN), ("map part of a page", GE_ALIGN), ("write past the buffer", GE_RANGE),
    ("write with offset wrap", GE_RANGE), ("write from outside memory", GE_RANGE), ("read to outside memory", GE_RANGE),
    ("misaligned write", GE_ALIGN), ("use after free", GE_HANDLE), ("use after free, slot reused", GE_HANDLE),
    ("double free", GE_HANDLE), ("forged generation", GE_HANDLE), ("buffer used as shader", GE_HANDLE),
    ("destroy the device", GE_HANDLE), ("dispatch without bindings", GE_BINDING), ("buffer freed while bound", GE_HANDLE),
    ("oversized dispatch", GE_LIMIT), ("submit with an open pass", GE_PASS), ("submit twice", GE_HANDLE),
    ("dispatch outside a pass", GE_PASS), ("binding past the buffer", GE_RANGE), ("unknown entry point", GE_SHADER),
    ("WGSL syntax error", WGSL_SYNTAX), ("WGSL source outside memory", GE_RANGE), ("256 GiB buffer", GE_LIMIT),
    ("exhaust buffer budget", GE_LIMIT), ("exhaust texture budget", GE_LIMIT), ("vertex fetch past the buffer", GE_RANGE),
    ("vertex layout mismatch", GE_LAYOUT), ("present a foreign texture", GE_HANDLE), ("encoder flood", GE_FULL),
    ("2 GiB shader", GE_LIMIT), ("uniform binding too small", GE_BINDING),
]

def build():
    """The verified core with the trap-site check, the bridge, the Linux server, `wgslc` and the guests.

    tools/build_cleverbox.sh builds the app and the Linux machine too; this needs neither."""
    clever, zig = os.environ.get("CLEVER_BIN", "clever"), os.environ.get("ZIG", "zig")
    minos = "-mmacosx-version-min=" + os.environ.get("MACOSX_DEPLOYMENT_TARGET", "27.0")
    warn = ["-Wall", "-Wextra", "-Werror"]
    desk = lambda *n: [os.path.join(ROOT, "desktop", x) for x in n]
    out = lambda *n: [os.path.join(OUT, x) for x in n]

    def run(*cmd):
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        if r.returncode:
            sys.exit(f"build failed: {' '.join(cmd)}\n" + "\n".join(l for l in (r.stdout + r.stderr).splitlines() if ": proven" not in l)[-4000:])
        return r.stdout

    def stale(target, *sources):
        return not os.path.exists(target) or any(os.path.getmtime(s) > os.path.getmtime(target) for s in sources)

    os.makedirs(OUT, exist_ok=True)
    jit = [os.path.join(ROOT, "out", "jit", f"{x}.o") for x in ("cw_interp", "cw_jit", "jit_host", "jit_cache")]
    if not all(map(os.path.exists, jit)):
        run("bash", "tools/build_unkernel.sh")
    changed = False

    def step(target, sources, *cmd):
        nonlocal changed
        if stale(target, *sources):
            run(*cmd)
            changed = True

    for src, name in ("webgpu_state", "cw_gpu"), ("webgpu_wgsl_msl", "cw_wgsl"):
        clvr, (c, h, o) = os.path.join(ROOT, "src", src + ".clvr"), out(name + ".c", name + ".h", name + ".o")
        if stale(o, clvr):
            run(clever, "c", clvr, "--require-noabort", "-o", c)
            run(clever, "header", clvr, "-o", h)
            assert "total: 0 sites" in run(clever, "checks", clvr), f"{src}: trap sites"
            assert not [l for l in open(clvr) if "unsafe" in l.split("//")[0]], f"{src}: unsafe"
            run("clang", "-O2", minos, "-w", "-c", c, "-o", o)
            changed = True
    inc = ["-I" + OUT] + ["-I" + os.path.join(ROOT, d) for d in ("out/jit", "jit", "desktop")]
    flags = ["-O3", "-mcpu=native", minos, *warn, *inc]
    heads = desk("metal_shim.h", "cleverbox_bridge.h", "wgpu_linux_bridge.h") + out("cw_gpu.h", "cw_wgsl.h")
    units = [("metal_shim.m", ["-fobjc-arc"]), ("cleverbox_bridge.c", ["-std=c23"]), ("wgpu_linux_bridge.c", ["-std=c23"])]
    for f, extra in units:
        step(*out(f[:-2] + ".o"), desk(f) + heads, "clang", *flags, *extra, "-c", *desk(f), "-o", *out(f[:-2] + ".o"))
    objs = out("cw_gpu.o", "cw_wgsl.o", "metal_shim.o", "cleverbox_bridge.o") + jit
    fw = [x for f in ("Foundation", "Metal", "QuartzCore") for x in ("-framework", f)]
    step(*out("libcleverbox.dylib"), objs + out("wgpu_linux_bridge.o"), "clang", minos, "-dynamiclib", *objs, *out("wgpu_linux_bridge.o"), *fw, "-o", *out("libcleverbox.dylib"))
    step(*out("cleverbox-wgpu"), objs + desk("wgpu_linux_bridge.c"), "clang", *flags, "-std=c23", "-DWLB_MAIN", *desk("wgpu_linux_bridge.c"), *objs, *fw, "-o", *out("cleverbox-wgpu"))
    step(*out("wgslc"), desk("wgslc.m") + out("cw_wgsl.o"), "clang", *flags, "-fobjc-arc", *desk("wgslc.m"), *out("cw_wgsl.o"), *fw, "-framework", "CoreGraphics", "-o", *out("wgslc"))
    guest = os.path.join(ROOT, "desktop", "guest")
    embeds = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(ROOT, "desktop", "shaders")) for f in fs] + [os.path.join(guest, f) for f in os.listdir(guest)]
    for f in ("gpu_test", "gfx_test", "compositor", "demo_shader"):
        step(*out(f + ".wasm"), embeds, zig, "cc", *WASM_FLAGS, *warn, os.path.join(guest, f + ".c"), "-o", *out(f + ".wasm"))
    for f in ("gfx_test", "compositor"):           # the same files as Linux and macOS programs
        native = ["-std=gnu2x", "-O2", "-ffp-contract=off", *warn, os.path.join(guest, f + ".c"), os.path.join(guest, "clever_wgpu_client.c"), "-o"]
        step(*out(f + "_linux"), embeds, zig, "cc", "-target", "aarch64-linux-musl", "-static", *native, *out(f + "_linux"))
        step(*out(f + "_mac"), embeds, "clang", minos, *native, *out(f + "_mac"))
    return changed


WASM_FLAGS = ["-target", "wasm32-freestanding", "-std=c23", "-O2", "-ffp-contract=off", "-nostdlib", "-mcpu=generic+bulk_memory+sign_ext+nontrapping_fptoint",
              "-Wl,--no-entry", "-Wl,--strip-all", "-Wl,-z,stack-size=65536"]
build()
lib = C.CDLL(os.path.join(OUT, "libcleverbox.dylib"))
P, U32, U64 = C.c_void_p, C.c_uint32, C.c_uint64
for name, res, args in [
    ("cb_gpu_create", P, [U64]), ("cb_gpu_free", None, [P]), ("cb_gpu_shim", P, [P]), ("cb_gpu_live", U32, [P]), ("cb_gpu_bytes", U64, [P]),
    ("cb_module_open", P, [C.c_char_p, C.c_size_t, P, C.c_char_p, C.c_size_t]), ("cb_module_free", None, [P]),
    ("cb_module_call", U32, [P, C.c_char_p, C.POINTER(U64), U32, C.POINTER(U64)]), ("cb_module_memory", P, [P, C.POINTER(U64)]),
    ("cb_module_info", None, [P, P]), ("ms_device_name", C.c_char_p, [P]), ("ms_stats", None, [P, P]), ("ms_wait", C.c_int, [P]),
    ("ms_surface_size", None, [P, U32, U32]), ("cb_screen_create", P, [P, P, U64]), ("cb_screen_draw", C.c_int, [P, U32, U32, U32]),
    ("cb_screen_free", None, [P]),
]:
    fn = getattr(lib, name)
    fn.restype, fn.argtypes = res, args


class Info(C.Structure):
    _fields_ = [("load_ms", C.c_double), ("jit_ms", C.c_double), ("functions", U32), ("native", U32), ("memory", U64)]


class Stats(C.Structure):
    _fields_ = [("presented", U64), ("fps", C.c_double), ("gpu_ms", C.c_double), ("errors", U64), ("direct", U64), ("staged", U64), ("steady_fps", C.c_double)]


class Guest:
    """A fresh sandbox: its own GPU table and its own Wasm instance."""

    def __init__(self, path, budget=512 << 20):
        self.gpu = lib.cb_gpu_create(budget)
        assert self.gpu, "no Metal device"
        wasm, err = open(path, "rb").read(), C.create_string_buffer(512)
        self.mod = lib.cb_module_open(wasm, len(wasm), self.gpu, err, 512)
        assert self.mod, err.value.decode()

    def call(self, name, *args):
        r = U64()
        a = (U64 * max(1, len(args)))(*args)
        trap = lib.cb_module_call(self.mod, name.encode(), a, len(args), C.byref(r))
        assert trap == 0, f"{name} trapped with {trap}"
        return r.value

    def read(self, ptr, n):
        size = U64()
        base = lib.cb_module_memory(self.mod, C.byref(size))
        assert ptr + n <= size.value
        return C.string_at(base + ptr, n)

    def close(self):
        lib.cb_module_free(self.mod)
        lib.cb_gpu_free(self.gpu)


checks = failures = 0


def check(what, ok, detail=""):
    global checks, failures
    checks += 1
    failures += not ok
    if not ok:
        print(f"  FAIL {what} {detail}")


def report(text):
    """Claim a section's result only when nothing in it failed."""
    if failures == report.seen:
        print("  ok   " + text)
    report.seen = failures


report.seen = 0


def bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def semantics_expected():
    """Values of semantics.wgsl by the rules of the WGSL specification."""
    i32 = lambda v: v & 0xFFFFFFFF
    steps, n = 0, 27
    while n != 1:
        n, steps = (n // 2 if n % 2 == 0 else 3 * n + 1), steps + 1
    e = [7, 0, 0x80000000, 0, 0x80000000, i32(-3), i32(-1), 2, 2147483520, 0, i32(-3),
         bits(0.1), bits(-3.25), 0xABCD, bits(6.5), bits(2 * 1 + 5 * 2 + 8 * 3), 72 - 30,
         99 * 3 + 1, 407, 100, (16384 - 4) // 4, steps, 10 + 1000 * 21 + 100000 * 20, 77 * 1000 + 99,
         88, -2 * 10 - 1 + 100, 7, 3, 1988, 1 + 90 + 800, 5, bits(1.5 * 4 + 1 + 1.5 + 2),
         8 + (31 << 8) + (3 << 16) + (1 << 24), 91, 16, 0xFF80FF00, 4 - 10 + 18, 128,
         bits(2 + 120 + 600 + 3000), 3, 6, 43, 1]
    return e


def test_compute(path):
    expect = semantics_expected()
    for naga in (0, 1):
        g = Guest(path)
        err = g.call("run_semantics", naga)
        check(f"semantics naga={naga}", err == 0, f"error {err} at {g.call('error_pos'):#x}")
        out = struct.unpack("<4096I", g.read(g.call("output_ptr"), 16384))
        for i, want in enumerate(expect):
            check(f"semantics[{i}] naga={naga}", out[i] == want, f"got {out[i]:#x}, want {want:#x}")
        check("untouched words", all(v == 0xDEADBEEF for v in out[len(expect):64]))
        for k in range(4):   # 2x2 workgroups: atomics and shared memory, barrier ordered
            check(f"workgroup {k}", out[64 + 2 * k:66 + 2 * k] == (36, 21), str(out[64 + 2 * k:66 + 2 * k]))
        log = struct.unpack("<64I", g.read(g.call("log_ptr"), 256))
        check("atomic log", log[0] == 32 and log[1:33] == (1,) * 32 and log[33] == 0, str(log[:34]))
        check("no leaked resources", lib.cb_gpu_live(g.gpu) == 1, str(lib.cb_gpu_live(g.gpu)))
        g.close()
    report(f"WGSL semantics: {len(expect)} values x 2 (hand-written and Naga-emitted WGSL), bit-exact")

    g = Guest(path)
    for seed in (1, 0x12345678, 0xFFFFFFFF):
        t = time.perf_counter()
        wrong = g.call("run_bulk", seed)
        ms = (time.perf_counter() - t) * 1e3
        check(f"bulk seed={seed:#x}", wrong == 0, f"{wrong:#x}")
        # the guest's check is repeated here, on the same zero-copy pages
        data = struct.unpack("<1048576I", g.read(g.call("words_ptr"), 4 << 20))
        s, bad = seed, 0
        for i in range(0, 1 << 20):
            s ^= s << 13 & 0xFFFFFFFF; s ^= s >> 17; s ^= s << 5 & 0xFFFFFFFF
            if i % 7 == 0:
                h = s ^ i
                for r in range(4):
                    h = (h ^ h >> 16) * 0x45D9F3B & 0xFFFFFFFF
                    h = h + (h << 3) + r & 0xFFFFFFFF
                bad += data[i] != h ^ h >> 16
        check(f"bulk host check seed={seed:#x}", bad == 0, str(bad))
    report(f"bulk compute: 3 x 1,048,576 words hashed in place (zero-copy), all exact; last run {ms:.2f} ms with the guest's own check")
    g.close()


def random_expr(rng, ty, depth, env):
    """A WGSL expression of type `ty` and its value. Parentheses appear only where WGSL needs them,
    so precedence and associativity are tested too; precedence levels follow the WGSL grammar."""
    M = 0xFFFFFFFF
    signed = lambda v: (v & M) - ((v & 0x80000000) << 1)
    wrap = {"u": lambda v: v & M, "i": signed, "f": float, "b": bool}[ty]
    if depth == 0 or rng.random() < 0.15:
        if ty == "b":
            v = rng.random() < 0.5
            return ("true" if v else "false"), v, 9
        if rng.random() < 0.6:
            return rng.choice(env[ty]) + (9,)
        v = rng.randrange(0, 9)
        if ty == "u" and rng.random() < 0.3:     # constant dividends that Metal's own `/` gets wrong
            v = 0xFFFFFFFF - rng.randrange(0, 160)
        return {"u": f"{v}u", "i": f"{v}i", "f": f"{v}.0"}[ty], wrap(v), 9
    sub = lambda t: random_expr(rng, t, depth - 1, env)
    paren = lambda e, need: e[0] if e[2] >= need else f"({e[0]})"
    k = rng.random()
    if ty == "b":
        if k < 0.6:
            t = rng.choice("uif")
            a, b, op = sub(t), sub(t), rng.choice(["<", "<=", ">", ">=", "==", "!="])
            v = {"<": a[1] < b[1], "<=": a[1] <= b[1], ">": a[1] > b[1], ">=": a[1] >= b[1], "==": a[1] == b[1], "!=": a[1] != b[1]}[op]
            return f"{paren(a, 5)} {op} {paren(b, 5)}", v, 4
        a, b = sub("b"), sub("b")
        if k < 0.7:
            return f"!{paren(a, 7)}", not a[1], 7
        op = rng.choice(["&&", "||"])
        return f"{paren(a, 4)} {op} {paren(b, 4)}", (a[1] and b[1]) if op == "&&" else (a[1] or b[1]), 1
    if k < 0.1:
        c, a, b = sub("b"), sub(ty), sub(ty)
        return f"select({a[0]}, {b[0]}, {c[0]})", b[1] if c[1] else a[1], 9
    if k < 0.25:
        a, b, f = sub(ty), sub(ty), rng.choice(["min", "max"])
        return f"{f}({a[0]}, {b[0]})", (min if f == "min" else max)(a[1], b[1]), 9
    if k < 0.32 and ty != "u":
        a = sub(ty)
        e = paren(a, 7)        # `--` is a reserved token
        return f"-({e})" if e[0] == "-" else f"-{e}", wrap(-a[1]) + 0, 7
    a, b = sub(ty), sub(ty)
    if ty == "f":      # values stay small integers, so every result is exact
        op = rng.choice("+-*") if abs(a[1] * b[1]) < 1e6 else rng.choice("+-")
    else:
        op = rng.choice(["+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>"])
    if op in "+-":
        return f"{paren(a, 5)} {op} {paren(b, 6)}", wrap(a[1] + b[1] if op == "+" else a[1] - b[1]), 5
    if op in "*/%":
        if op == "*":
            v = wrap(a[1] * b[1])
        else:          # total in WGSL: x / 0 = x, x % 0 = 0, and the same for INT_MIN / -1
            x, y = a[1], b[1]
            if y == 0 or (ty == "i" and x == -2**31 and y == -1):
                y = 1
            q = abs(x) // abs(y) * (1 if (x < 0) == (y < 0) else -1)
            v = wrap(q if op == "/" else x - q * y)
        return f"{paren(a, 6)} {op} {paren(b, 7)}", v, 6
    if op in "&|^":
        return f"{paren(a, 7)} {op} {paren(b, 7)}", wrap(a[1] & b[1] if op == "&" else a[1] | b[1] if op == "|" else a[1] ^ b[1]), 2
    s = random_expr(rng, "u", depth - 1, env)
    n = s[1] & 31
    return f"{paren(a, 7)} {op} {paren(s, 7)}", wrap(a[1] << n if op == "<<" else a[1] >> n), 3


def test_expressions(path, rounds=40, per=150):
    import random
    g = Guest(path)
    size = U64()
    base = lib.cb_module_memory(g.mod, C.byref(size))
    total = 0
    for r in range(rounds):
        rng = random.Random(1000 + r)
        words = [rng.choice([0, 1, 2, 3, 5, 31, 32, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, rng.getrandbits(32)]) for _ in range(8)]
        small = [rng.randrange(-9, 10) for _ in range(8)]
        C.memmove(base + g.call("input_ptr"), struct.pack("<16I", *words, *(s & 0xFFFFFFFF for s in small)), 64)
        env = {"u": [(f"u{i}", w) for i, w in enumerate(words)], "i": [(f"i{i}", w - ((w & 0x80000000) << 1)) for i, w in enumerate(words)],
               "f": [(f"f{i}", float(s)) for i, s in enumerate(small)]}
        exprs = [(t,) + random_expr(rng, t, rng.randrange(1, 6), env) for t in (rng.choice("uuiiffb") for _ in range(per))]
        conv = {"u": "{}", "i": "bitcast<u32>({})", "f": "bitcast<u32>({} + 0.0)", "b": "select(0u, 1u, {})"}
        src = ("@group(0) @binding(0) var<storage, read> input: array<u32>;\n@group(0) @binding(1) var<storage, read_write> output: array<u32>;\n"
               "@compute @workgroup_size(1) fn exprs() {\n"
               + "".join(f"  let u{i} = input[{i}]; let i{i} = bitcast<i32>(u{i}); let f{i} = f32(bitcast<i32>(input[{i + 8}]));\n" for i in range(8))
               + "".join(f"  output[{k}] = {conv[t].format(e)};\n" for k, (t, e, _, _) in enumerate(exprs)) + "}\n").encode()
        assert len(src) < 65536
        C.memmove(base + g.call("source_ptr"), src, len(src))
        err = g.call("run_exprs", len(src))
        pos = g.call("error_pos")
        check(f"expressions round {r}", err == 0, f"error {err}: {src.decode().splitlines()[(pos >> 16) - 1][:200] if err else ''}")
        out = struct.unpack(f"<{per}I", g.read(g.call("output_ptr"), per * 4))
        for k, (t, e, v, _) in enumerate(exprs):
            want = bits(v + 0.0) if t == "f" else int(v) & 0xFFFFFFFF
            same = out[k] == want or (t == "f" and v == 0 and out[k] in (0, 0x80000000))
            check("expression", same, f"{e} = {out[k]:#x}, want {want:#x}")
            total += 1
    g.close()
    report(f"expressions: {total} random typed expression trees agree with an independent evaluator")


def expected_image():
    """pipeline.wgsl by the rasterisation rules: pixel centres, top-left rule, CCW is front."""
    px = bytearray()
    for j in range(64):
        for i in range(64):
            c = (0, 0, 255, 255)
            if 32 <= i and j < 32 and i - j < 32: c = (255, 0, 255, 255)      # back face
            for x in (i, i - 16):                                             # two instances
                if 0 <= x and j >= 32 and j - x > 32: c = (255, 0, 0, 255)
            px += bytes(c)
    return bytes(px)


def test_render(path):
    want = expected_image()
    for naga in (0, 1):
        g = Guest(path)
        err = g.call("run_render", naga)
        check(f"render naga={naga}", err == 0, f"error {err} at {g.call('error_pos'):#x}")
        got = g.read(g.call("image_ptr"), 16384)
        wrong = [k // 4 for k in range(0, 16384, 4) if got[k:k + 4] != want[k:k + 4]]
        check(f"framebuffer naga={naga}", not wrong, f"{len(wrong)} pixels, first {[(w % 64, w // 64) for w in wrong[:4]]}")
        g.close()
    report(f"render: 64x64 framebuffer equals the CPU model, sha256 {hashlib.sha256(got).hexdigest()[:16]}")


# ---- desktop/guest/gfx_test.c: the expected pictures, from the rules of WebGPU ----

GFX = ["textured", "filtered", "blending", "depth", "indexed", "scissor", "targets", "stencil", "hostile", "indirect", "copies", "formats", "varyings", "textures"]
IMAGE = 64 * 64 * 4
BLACK = (0, 0, 0, 255)


def picture(f):
    return b"".join(bytes(f(i, j)) for j in range(64) for i in range(64))


def rects(*rs, back=BLACK):
    """Later rectangles (x0, y0, x1, y1, colour) cover earlier ones."""
    def px(i, j):
        c = back
        for x0, y0, x1, y1, colour in rs:
            if x0 <= i < x1 and y0 <= j < y1:
                c = colour
        return c
    return picture(px)


def unorm(v):
    return int(min(max(v, 0), 1) * 255 + 0.5)


def texel8(x, y):
    return (x * 32 + y & 255, y * 32, (x ^ y) * 16, 255)


def model_textured():
    def px(i, j):
        if 8 <= i < 40 and 8 <= j < 40:
            c = texel8(int((1 - (i - 7.5) / 32) * 8), (j - 8) // 4)
            return tuple(unorm(a / 255 * b / 255) for a, b in zip(c, (0x80, 0xFF, 0x40, 0xFF)))
        return texel8(i // 8, j // 8)
    return [picture(px)]


def model_filtered():
    corner = {(0, 0): (0, 0, 0, 255), (1, 0): (200, 0, 40, 255), (0, 1): (0, 100, 80, 255), (1, 1): (200, 100, 120, 255)}
    clamp = lambda k: min(max(k, 0), 1)
    mirror = lambda k: (0, 1, 1, 0)[k % 4]

    def px(i, j):
        wrap, u, v = (clamp, (i + 0.5) / 32, (j + 0.5) / 64) if i < 32 else (mirror, (i - 31.5) / 16, (j + 0.5) / 32)
        x, y = u * 2 - 0.5, v * 2 - 0.5
        x0, y0 = math.floor(x), math.floor(y)
        fx, fy = x - x0, y - y0
        return tuple(round(sum(corner[wrap(x0 + a), wrap(y0 + b)][c] * (fx if a else 1 - fx) * (fy if b else 1 - fy) for a in (0, 1) for b in (0, 1))) for c in range(4))
    return [picture(px)]


def model_blending():
    s, d, k = [v / 255 for v in (200, 100, 50, 128)], [v / 255 for v in (64, 128, 192, 100)], (0.25, 0.5, 0.75, 1)
    a = s[3]
    tiles = [
        [s[c] + d[c] * (1 - a) for c in range(4)],
        [s[c] * a + d[c] * (1 - a) for c in range(3)] + [s[3] + d[3] * (1 - a)],
        [s[c] + d[c] for c in range(4)],
        [s[c] * d[c] for c in range(3)] + [s[3]],
        [min(s[c], d[c]) for c in range(3)] + [max(s[3], d[3])],
        [s[c] - d[c] for c in range(3)] + [d[3] - s[3]],
        [s[c] * k[c] + d[c] * (1 - k[c]) for c in range(3)] + [d[3]],
        s,
    ]
    return [picture(lambda i, j: tuple(unorm(v) for v in tiles[i // 16 + j // 32 * 4]))]


def model_depth():
    passes = [None, lambda a, b: False, lambda a, b: a < b, lambda a, b: a == b, lambda a, b: a <= b, lambda a, b: a > b, lambda a, b: a != b, lambda a, b: a >= b, lambda a, b: True]
    draws = [(0, 16, .25, (255, 0, 0, 255), 1), (16, 32, .5, (0, 255, 0, 255), 1), (32, 48, .75, (0, 0, 255, 255), 1),
             (48, 64, .3, (16, 16, 16, 255), 0), (48, 64, .25, (255, 255, 0, 255), 1), (48, 64, .4, (0, 255, 255, 255), 1)]

    def px(i, j):
        z, c = .5, BLACK
        for y0, y1, depth, colour, write in draws:
            if y0 <= j < y1 and passes[i // 8 + 1](depth, z):
                c, z = colour, depth if write else z
        return c
    return [picture(px)]


def model_indexed():
    red = (255, 0, 0, 255)
    return [rects((40, 40, 56, 56, (0, 255, 0, 255)), (16, 32, 24, 40, red), (0, 48, 8, 56, red), (16, 48, 24, 56, red),
                  (4, 4, 12, 12, (0, 0, 255, 255)), (20, 4, 28, 28, (255, 255, 0, 255)))]


def model_targets():
    inside = lambda i, j: (2 if 16 <= i < 40 else 1 if i < 16 else 0) if j < 32 else 0
    number = lambda i, j: struct.pack("<I", j << 16 | i << 4 | inside(i, j) - 1) if inside(i, j) else struct.pack("<I", 9)
    return [picture(lambda i, j: (0x11, 0x22, 0x33, 0x44) if inside(i, j) else (0,) * 4),
            picture(lambda i, j: (0, 255, 0x44, 0x11) if inside(i, j) else (0, 255, 255, 0)), picture(number)]


def model_stencil():
    def px(i, j):
        ring = 256 <= (i - 31.5) ** 2 + (j - 31.5) ** 2 <= 1024
        square = 16 <= i < 48 and 16 <= j < 48
        return (255, 0, 0, 255) if ring and not square else (0, 255, 0, 255) if square and not ring else BLACK
    return [picture(px)]


def model_copies():
    def px(i, j):
        if 10 <= i < 40 and 20 <= j < 25:
            return struct.pack("<I", 0xFF000000 | (64 + (j - 20) * 64 + i - 10) * 0x010203)
        if 50 <= i < 56 and 40 <= j < 47:
            return texel8(i - 48, j - 39)
        return (0,) * 4
    return [picture(px)]


WHITE = (255,) * 4
GFX_MODEL = {
    "textured": model_textured, "filtered": model_filtered, "blending": model_blending, "depth": model_depth, "indexed": model_indexed,
    "scissor": lambda: [rects((8, 8, 24, 20, WHITE), (48, 56, 64, 64, WHITE), (32, 4, 48, 24, WHITE), (0, 40, 8, 56, WHITE))],
    "targets": model_targets, "stencil": model_stencil,
    "hostile": lambda: [picture(lambda i, j: (0, 255, 0, 255) if i >= 32 and i < j else BLACK)],
    "indirect": lambda: [rects((16, 16, 48, 24, WHITE))], "copies": model_copies,
}


def check_gfx(name, got, what):
    """Compare one case's output with its model. Filtering weights have 8 bits in hardware, so that
    picture may differ by 1; everything else is exact."""
    if name in GFX_MODEL:
        for k, want in enumerate(GFX_MODEL[name]()):
            part, slack = got[k * IMAGE:(k + 1) * IMAGE], name == "filtered"
            wrong = [p // 4 for p in range(0, IMAGE, 4) if part[p:p + 4] != want[p:p + 4] and not (slack and all(abs(a - b) <= 1 for a, b in zip(part[p:p + 4], want[p:p + 4])))]
            first = [(w % 64, w // 64, tuple(part[w * 4:w * 4 + 4]), tuple(want[w * 4:w * 4 + 4])) for w in wrong[:3]]
            check(f"{what} {name}[{k}]", not wrong, f"{len(wrong)} pixels, first (x, y, got, want) {first}")
    elif name == "formats":
        srgb = lambda v: unorm(1.055 * v ** (1 / 2.4) - 0.055)
        want = [struct.pack("<4e", .4, .2, .75, 1), bytes([102]), bytes([102, 51]), struct.pack("<I", 409 | 205 << 10 | 767 << 20 | 3 << 30),
                bytes([srgb(.4), srgb(.2), srgb(.75), 255]), bytes([191, 51, 102, 255]), struct.pack("<f", .4)]
        for k, w in enumerate(want):
            for row in range(4):
                at = k * 1024 + row * 256
                check(f"{what} format {k} row {row}", got[at:at + 4 * len(w)] == w * 4, f"{got[at:at + len(w)].hex()} want {w.hex()}")
    elif name == "varyings":
        for j in range(64):
            for i in range(64):
                p = (j * 64 + i) * 4
                u, v = (i + .5) / 64, (j + .5) / 64
                a, b, z = got[p:p + 4], got[IMAGE + p:IMAGE + p + 4], struct.unpack_from("<f", got, 2 * IMAGE + p)[0]
                check(f"{what} varying ({i}, {j})", a[0] == unorm(u) and a[1] == unorm(v) and abs(a[2] - (u + v) / 2 * 255) < 1 and a[3] == 0, str(tuple(a)))
                d, colour = (u, (0, 255, 0, 255)) if j < 32 else (1 - u, (255, 0, 255, 255))
                check(f"{what} frag_depth ({i}, {j})", tuple(b) == (colour if d < .5 else BLACK) and abs(z - min(d, .5)) < 1e-6, f"{tuple(b)} {z}")
    else:
        r = struct.unpack_from("<64I", got)
        want = [44, 1, 6000, 15000, 20000, 15000, 15000, 0, 15000, 9000, 10000, 6000, 5000, 0, 1000, 750, 203, 103, 5, 750, 2000, 1000, 500, 750, 4, 12000,
                704, 0x12, 0xFF0, 0x4000817F, 0xC0003C00, 1000, 10, 7100, 844, 11314, 2718, 2303, 2000, 3000, 250, 2000, 14000, 25000, 36000, 4, 100, 0x600D]
        for k, w in enumerate(want):
            check(f"{what} textures[{k}]", abs(r[k] - w) <= (60 if k in (6, 7, 8) else 0), f"{r[k]}, want {w}")
        for y in range(4):
            check(f"{what} storage texture row {y}", got[1024 + y * 256:1040 + y * 256] == b"".join(bytes((x, y, x * y, 255)) for x in range(4)))


def test_gfx(path):
    sums = {}
    for naga in (0, 1):
        for k, name in enumerate(GFX):
            g = Guest(path)
            err = g.call("gfx_case", k, naga)
            check(f"{name} naga={naga}", err == 0, f"error {err} at {g.call('gfx_error_pos'):#x}")
            got = g.read(g.call("gfx_image"), g.call("gfx_image_size"))
            check_gfx(name, got, f"naga={naga}")
            check(f"{name} leaves nothing", lib.cb_gpu_live(g.gpu) == 1, str(lib.cb_gpu_live(g.gpu)))
            g.close()
            sums.setdefault(name, hashlib.sha256(got).hexdigest()[:12])
            check(f"{name} is the same from both shader versions", sums[name] == hashlib.sha256(got).hexdigest()[:12])
    report(f"drawing: {len(GFX)} cases x 2 shader versions equal their CPU models: " + ", ".join(f"{n} {s}" for n, s in sums.items()))
    return sums


def compile_all(files, *options):
    """Our compiler, then Apple's, on each file. Returns {file: last field of the report}."""
    r = subprocess.run([os.path.join(OUT, "wgslc"), "--metal", *options, *files], capture_output=True, text=True)
    res = {}
    for line in r.stdout.splitlines() + r.stderr.splitlines():
        for f in files:
            if line.startswith(f + ":") and ("Metal: " in line or ": error " in line) and "mutant" not in line:
                res[f] = "ok" if line.endswith("Metal: accepted") else line[len(f) + 1:]
    return res, r.stdout


def test_naga_corpus():
    """Shaders of Naga's own test suite, as written and as Naga's WGSL writer emits them."""
    tests = os.path.join(ROOT, "desktop", "shaders", "tests")
    files = sorted(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(ROOT, "desktop", "shaders")) for f in fs if f.endswith(".wgsl"))
    res, _ = compile_all(files)
    for f in files:
        check(f"compile {os.path.relpath(f, tests)}", res.get(f) == "ok", str(res.get(f)))
    _, log = compile_all(files, "--seed", "5", "--fuzz", "200")
    fuzz = [l.split() for l in log.splitlines() if ": fuzz " in l]
    accepted, rejected = sum(int(l[4]) for l in fuzz), sum(int(l[6]) for l in fuzz)
    check("every file fuzzed", len(fuzz) == len(files))
    check("Metal accepts every mutant that we accept", rejected == 0, str(rejected))
    report(f"shaders: {len(files)} files (Naga's test suite, its WGSL output, our own) compile to MSL that Metal accepts; "
           f"of {200 * len(files)} mutants {accepted} passed our checks and Metal rejected {rejected}")
    naga = os.environ.get("NAGA_TESTS")     # .../wgpu/naga/tests: the whole suite
    if naga:
        for kind, floor in (("in", 122), ("out", 127)):
            d = os.path.join(naga, kind, "wgsl")
            files = sorted(os.path.join(d, f) for f in os.listdir(d) if f.endswith(".wgsl"))
            res, _ = compile_all(files)
            ok, bad = sum(v == "ok" for v in res.values()), sum("REJECTED" in v for v in res.values())
            check(f"Naga suite {kind}", ok >= floor and bad == 0, f"{ok} ok, {bad} rejected")
            report(f"Naga's whole suite, {kind}puts: {ok} of {len(files)} compile, {bad} rejected by Metal, the others refused by our compiler")


def test_scene(path):
    """The demo picture itself: the background, the lit object and the floor must all be there."""
    g = Guest(path)
    err = g.call("run_scene", 0)
    check("scene", err == 0, f"error {err}")
    im = g.read(g.call("scene_ptr"), 65536)
    px = [im[k:k + 3] for k in range(0, 65536, 4)]
    luma = [sum(p) / 3 for p in px]
    check("scene has many colours", len(set(px)) > 2000, f"{len(set(px))}")
    check("scene has contrast", max(luma) - min(luma) > 90, f"{min(luma):.0f}..{max(luma):.0f}")
    check("scene is not saturated", sum(v > 250 for v in luma) < 0.05 * len(luma))
    report(f"scene: plasma.wgsl shows {len(set(px))} colours, luma {min(luma):.0f}..{max(luma):.0f}")
    g.close()


def test_attacks(path):
    g = Guest(path)
    check("attack count", g.call("attack_count") == len(ATTACKS))
    g.close()
    for k, (what, want) in enumerate(ATTACKS):
        g = Guest(path)
        got = g.call("attack", k)
        check(f"attack: {what}", got == want, f"error {got}, want {want}")
        check(f"sandbox alive after: {what}", k in (27, 28, 32) or g.call("run_render", 0) == 0)
        g.close()
    report(f"attacks: {len(ATTACKS)} refused with the expected error; the sandbox keeps working after them")


R, A, U, L, H, LA, B, PA = GE_RANGE, GE_ALIGN, GE_USAGE, GE_LIMIT, GE_HANDLE, GE_LAYOUT, GE_BINDING, GE_PASS
GFX_ATTACKS = [R, R, R, R, R, U, H, H, L, U, U, U, L, L,          # uploads, textures, samplers
               R, R, R, R, U, B, B, B, B, B, U, H, R, U, R,       # index buffers, bindings, indirect arguments
               U, LA, LA, L, L, L, LA,                            # attachments
               L, L, LA, L, L, L, L, L,                           # pipelines, viewports
               R, R, A, R, LA, U, PA, B, U, 0, R]                 # copies, bind groups, a target freed in its pass, a wild pointer


def test_gfx_attacks(path):
    g = Guest(path)
    check("drawing attack count", g.call("gfx_attacks") == len(GFX_ATTACKS))
    g.close()
    for k, want in enumerate(GFX_ATTACKS):
        g = Guest(path)
        got = g.call("gfx_attack", k)
        check(f"drawing attack {k}", got == want, f"error {got}, want {want}")
        s = Stats()
        lib.ms_wait(lib.cb_gpu_shim(g.gpu))
        lib.ms_stats(lib.cb_gpu_shim(g.gpu), C.byref(s))
        check(f"GPU saw nothing of drawing attack {k}", s.errors == 0, str(s.errors))
        check(f"sandbox alive after drawing attack {k}", g.call("gfx_case", 4, 0) == 0)
        g.close()
    report(f"drawing attacks: {len(GFX_ATTACKS) - 1} refused with the expected error, 1 freed target kept alive; no GPU error, the sandbox keeps working")


def test_screen():
    """The /dev/fb0 path: XRGB pixels in shared pages, drawn by a WGSL shader."""
    import mmap
    gpu = lib.cb_gpu_create(64 << 20)
    region = mmap.mmap(-1, 1 << 20)
    addr = C.addressof(C.c_char.from_buffer(region))
    lib.ms_surface_size(lib.cb_gpu_shim(gpu), 320, 240)
    s = lib.cb_screen_create(gpu, addr, 1 << 20)
    check("screen", bool(s))
    check("screen frame", lib.cb_screen_draw(s, 320, 240, 1280) == 0)
    check("screen refuses a mode larger than its memory", lib.cb_screen_draw(s, 4096, 4096, 16384) == 1)
    check("screen gpu", lib.ms_wait(lib.cb_gpu_shim(gpu)) == 0)
    lib.cb_screen_free(s)
    check("screen frees everything", lib.cb_gpu_live(gpu) == 1)
    lib.cb_gpu_free(gpu)
    report("framebuffer: shared XRGB8888 pages drawn by framebuffer.wgsl, oversized modes refused")


def test_demo(path):
    g = Guest(path)
    shim = lib.cb_gpu_shim(g.gpu)
    lib.ms_surface_size(shim, 1280, 720)
    check("demo_init", g.call("demo_init") == 0)
    n, t = 300, time.perf_counter()
    for k in range(n):
        check("demo_frame", g.call("demo_frame", bits(k / 120)) == 0)
    check("demo gpu", lib.ms_wait(shim) == 0)
    dt, s = time.perf_counter() - t, Stats()
    lib.ms_stats(shim, C.byref(s))
    check("demo frames finished", s.presented == n and s.errors == 0, f"{s.presented} {s.errors}")
    check("demo leaks nothing", lib.cb_gpu_live(g.gpu) == 5, str(lib.cb_gpu_live(g.gpu)))
    report(f"demo: {n} offscreen 1280x720 frames from Wasm in {dt * 1e3:.0f} ms = {n / dt:.0f} FPS unthrottled")
    g.close()


def main():
    guest, demo = os.path.join(OUT, "gpu_test.wasm"), os.path.join(OUT, "demo_shader.wasm")
    g = Guest(guest)
    i = Info()
    lib.cb_module_info(g.mod, C.byref(i))
    print(f"GPU: {lib.ms_device_name(lib.cb_gpu_shim(g.gpu)).decode()}; guest: {i.native}/{i.functions} functions native, load {i.load_ms:.2f} ms, JIT {i.jit_ms:.2f} ms")
    check("guest is native code", i.native == i.functions)
    g.close()
    test_compute(guest)
    test_expressions(guest)
    test_render(guest)
    test_naga_corpus()
    test_gfx(os.path.join(OUT, "gfx_test.wasm"))
    test_scene(guest)
    test_attacks(guest)
    test_gfx_attacks(os.path.join(OUT, "gfx_test.wasm"))
    test_screen()
    test_demo(demo)
    print(f"{checks - failures}/{checks} checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
