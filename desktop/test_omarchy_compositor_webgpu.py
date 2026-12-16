#!/usr/bin/env python3
"""The Omarchy-style compositor (desktop/guest/compositor.c) on the real GPU, by three routes:

  1. as a Wasm guest in the cleverWASM JIT,
  2. as a native process that sends WebGPU calls over a Unix socket and over a ring file,
  3. as a static aarch64 Linux program inside the unkernel guest, over a ring file on a 9P mount.

The picture is checked against a CPU model of every pixel, the 3D scene against a ray caster, the
text by reading it back from the framebuffer, and the routes against each other, byte for byte.

    python3 desktop/test_omarchy_compositor_webgpu.py [--save DIR]

Route 3 needs the Linux image: UNKERNEL_WASM=.../unkernel.wasm (or the path that tools/ uses).
"""
import ctypes as C
import hashlib
import math
import os
import random
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_webgpu_metal as base
from test_webgpu_metal import OUT, ROOT, Guest, Stats, check, lib, report

SERVER = os.path.join(OUT, "cleverbox-wgpu")
UNKERNEL = os.environ.get("UNKERNEL_WASM", "/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm")
HOST = os.path.join(ROOT, "out", "unkernel_host")
TILES, CUBES, BAR, ALL, SOLID = 1, 2, 4, 7, 8
TIMES = (0, 1234567, 7654321)                 # microseconds, as in compositor.c --shots
SOURCE = os.path.join(ROOT, "desktop", "guest", "compositor.c")
PALETTE = [0, 0xC0CAF5, 0x565F89, 0x7AA2F7, 0x7DCFFF, 0x9ECE6A, 0xBB9AF7, 0xFF9E64, 0xF7768E, 0xE0AF68, 0x1A1B26]
for name, res, args in [("ms_window_open", C.c_int, [C.c_void_p, C.c_uint32, C.c_uint32, C.c_char_p]), ("ms_window_pump", None, [C.c_void_p]), ("ms_window_refresh", C.c_double, [C.c_void_p])]:
    fn = getattr(lib, name)
    fn.restype, fn.argtypes = res, args

pitch_of = lambda w, bpp=4: w * bpp + 255 & ~255
sha = lambda b: hashlib.sha256(b).hexdigest()[:16]


class Desktop(Guest):
    def __init__(self):
        super().__init__(os.path.join(OUT, "compositor.wasm"), budget=1 << 30)
        err = self.call("compositor_init")
        check("compositor_init", err == 0, f"error {err} at {self.call('compositor_shader_error'):#x}")

    def shot(self, w, h, us, show=ALL):
        err = self.call("compositor_shot", w, h, us, show, 0)
        check(f"shot {w}x{h} at {us}", err == 0, f"error {err}")
        return self.read(self.call("compositor_pixels"), pitch_of(w) * h)

    def faces(self, w, h, us):
        cw, ch = w * 36 // 100, h * 46 // 100
        check("faces", self.call("compositor_shot", w, h, us, ALL, 1) == 0)
        d = self.read(self.call("compositor_pixels"), pitch_of(cw, 1) * ch)
        return cw, ch, [d[y * pitch_of(cw, 1):y * pitch_of(cw, 1) + cw] for y in range(ch)]

    def quad(self, k):
        f = struct.unpack("<24f", self.read(self.call("compositor_quad", k), 96))
        return dict(rect=f[0:4], tint=f[4:8], a=f[8:11], b=f[12:15], radius=f[16], border=f[17], reach=f[18], opacity=f[19], inner=f[20:22], angle=f[22:24])

    def surface(self, k):
        w, h, cols, rows, _, px = struct.unpack("<6I", self.read(self.call("compositor_surface", k), 24))
        return w, h, cols, rows, self.read(px, w * h * 4)


def save(path, w, h, bgra):
    p = pitch_of(w)
    rows = bytearray()
    for y in range(h):
        r = bytearray(3 * w)
        line = bgra[y * p:y * p + 4 * w]
        r[0::3], r[1::3], r[2::3] = line[2::4], line[1::4], line[0::4]
        rows += b"\0" + r
    part = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + part(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + part(b"IDAT", zlib.compress(bytes(rows), 6)) + part(b"IEND", b""))


# ---- A second implementation of compositor.wgsl, in double precision ----
# It shows that our compiler, the state machine and Metal do what the shader says, pixel by pixel.

M = 0xFFFFFFFF
clamp = lambda v, a=0.0, b=1.0: a if v < a else b if v > b else v
mix = lambda a, b, t: a + (b - a) * t
store = lambda c: tuple(int(clamp(v) * 255 + 0.5) / 255 for v in c)


def smoothstep(a, b, x):
    t = clamp((x - a) / (b - a))
    return t * t * (3 - 2 * t)


def mix3(a, b, t):
    return (mix(a[0], b[0], t), mix(a[1], b[1], t), mix(a[2], b[2], t))


def wallpaper(w, h):
    def hash2(x, y):
        v = (x * 0x9E3779B1 ^ y * 0x85EBCA77) & M
        v = (v ^ v >> 15) * 0x2C1B3C6D & M
        return ((v ^ v >> 12) & 0xFFFF) / 65535

    def noise(x, seed):
        i = math.floor(x)
        f = x - i
        return mix(hash2(i + 4096, seed), hash2(i + 4097, seed), f * f * (3 - 2 * f))

    ridge = lambda x, s: noise(x * 3, s) * .55 + noise(x * 7, s + 1) * .28 + noise(x * 17, s + 2) * .12 + noise(x * 41, s + 3) * .05
    aspect = w / h
    tops = [[.55 + k / 4 * .3 - ridge((x + .5) / w * aspect * (.6 + k / 4) + k * 3.7, k * 8 + 1) * (.28 - .1 * k / 4) for x in range(w)] for k in range(5)]
    near = [mix3((.47, .32, .5), (.06, .065, .11), (k / 4) ** .7) for k in range(5)]
    out = []
    for y in range(h):
        v = (y + .5) / h
        sky = mix3((.06, .065, .12), (.26, .2, .42), smoothstep(0, .55, v))
        sky = mix3(sky, (.73, .42, .55), smoothstep(.4, .78, v) * .8)
        sky = mix3(sky, (1, .62, .39), smoothstep(.62, .86, v) * .65)
        dark = 1 - smoothstep(.2, .6, v)
        row = []
        for x in range(w):
            star = hash2(y // 2 + 77, x // 2 + 77) * .9 * dark if hash2(x // 2, y // 2) > .9988 else 0
            c = (sky[0] + .8 * star, sky[1] + .87 * star, sky[2] + star)
            sun = math.hypot((x + .5) / w * aspect - aspect * .64, v - .6)
            c = mix3(c, (1, .83, .62), 1 - smoothstep(.118, .121, sun))
            g = math.exp(-sun * 5) * .35
            c = (c[0] + .9 * g, c[1] + .4 * g, c[2] + .35 * g)
            for k in range(5):
                d = v - tops[k][x]
                cover = clamp(d * h + .5)
                if cover:
                    c = mix3(c, mix3(near[k], (.85, .5, .5), clamp(d * 1.6) * (1 - k / 4) * .6), cover)
            row.append(store(c))
        out.append(row)
    return out


def bilinear(t, u, v):
    h, w = len(t), len(t[0])
    x, y = u * w - .5, v * h - .5
    x0, y0 = math.floor(x), math.floor(y)
    fx, fy = x - x0, y - y0
    xa, xb = min(max(x0, 0), w - 1), min(max(x0 + 1, 0), w - 1)
    ra, rb = t[min(max(y0, 0), h - 1)], t[min(max(y0 + 1, 0), h - 1)]
    p, q, r, s = (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy
    a, b, c, d = ra[xa], ra[xb], rb[xa], rb[xb]
    return (a[0] * p + b[0] * q + c[0] * r + d[0] * s, a[1] * p + b[1] * q + c[1] * r + d[1] * s, a[2] * p + b[2] * q + c[2] * r + d[2] * s)


def blurred(src):
    """Dual Kawase: three steps down to an eighth, two steps up to a half."""
    H, W = len(src), len(src[0])

    def step(t, shift, taps, unit, total):
        w, h = -(-W >> shift), -(-H >> shift)
        dx, dy = unit / len(t[0]), unit / len(t)
        out = []
        for y in range(h):
            row = []
            for x in range(w):
                a = b = c = 0
                for ox, oy, k in taps:
                    s = bilinear(t, (x + .5) / w + ox * dx, (y + .5) / h + oy * dy)
                    a += s[0] * k; b += s[1] * k; c += s[2] * k
                row.append(store((a / total, b / total, c / total)))
            out.append(row)
        return out

    down = [(0, 0, 4), (-1, -1, 1), (1, -1, 1), (-1, 1, 1), (1, 1, 1)]
    up = [(-2, 0, 1), (2, 0, 1), (0, 2, 1), (0, -2, 1), (-1, 1, 2), (1, 1, 2), (1, -1, 2), (-1, -1, 2)]
    t = step(step(step(src, 1, down, 1, 8), 2, down, 1, 8), 3, down, 1, 8)
    return step(step(t, 2, up, .5, 12), 1, up, .5, 12)


def rounded(px, py, hw, hh, r):
    x, y = abs(px) - hw + r, abs(py) - hh + r
    return math.hypot(max(x, 0), max(y, 0)) + min(max(x, y), 0) - r


def shadow(img, q):
    (x, y, w, h), reach = q["rect"], q["reach"]
    for j in range(max(0, int(y - reach)), min(len(img), math.ceil(y + h + reach))):
        for i in range(max(0, int(x - reach)), min(len(img[0]), math.ceil(x + w + reach))):
            fall = 1 - clamp(rounded(i + .5 - x - w / 2, j + .5 - y - h / 2, w / 2, h / 2, q["radius"]) / reach)
            keep = 1 - q["opacity"] * fall * fall
            img[j][i] = store(tuple(v * keep for v in img[j][i]))


def window(img, q, client, behind, solid):
    """`client(x, y)`: premultiplied texel at a position in the window, or None where it is unknown."""
    x, y, w, h = q["rect"]
    H, W = len(img), len(img[0])
    tint, hide = q["tint"][:3], 1 if solid else q["tint"][3]
    for j in range(max(0, int(y)), min(H, math.ceil(y + h))):
        for i in range(max(0, int(x)), min(W, math.ceil(x + w))):
            cx, cy = i + .5 - x - w / 2, j + .5 - y - h / 2
            d = rounded(cx, cy, w / 2, h / 2, q["radius"])
            cover = clamp(.5 - d) * q["opacity"]
            if not cover:
                continue
            top = client(math.floor(i + .5 - x - q["inner"][0]), math.floor(j + .5 - y - q["inner"][1]))
            if top is None or img[j][i] is None:
                img[j][i] = None
                continue
            glass = tint if hide == 1 else mix3(bilinear(behind, (i + .5) / W, (j + .5) / H), tint, hide)
            c = tuple(top[k] + glass[k] * (1 - top[3]) for k in range(3))
            edge = clamp(d + q["border"] + .5) * min(q["border"], 1)
            c = mix3(c, mix3(q["a"], q["b"], clamp(cx / w * q["angle"][0] + cy / h * q["angle"][1] + .5)), edge)
            img[j][i] = store(tuple(c[k] * cover + img[j][i][k] * (1 - cover) for k in range(3)))


def texels(surface):
    w, h, _, _, px = surface
    none = (0, 0, 0, 0)
    return lambda x, y: tuple(v / 255 for v in px[(y * w + x) * 4:(y * w + x) * 4 + 4]) if 0 <= x < w and 0 <= y < h else none


def cube_client(cw, ch, faces):
    at = lambda x, y: faces[min(max(y, 0), ch - 1)][min(max(x, 0), cw - 1)]

    def px(x, y):
        here = at(x, y)
        if here != at(x + 2, y) or here != at(x, y + 2):
            return (.49, .81, 1, 1)
        return None if here else (0, 0, 0, 0)          # shaded cube: the ray caster checks it
    return px


def compare(what, got, want, limit):
    """Largest and mean difference in 1/255, over the pixels the model knows."""
    h, w, p = len(want), len(want[0]), pitch_of(len(want[0]))
    worst, where, total, known, over = 0, None, 0, 0, 0
    for y in range(h):
        line = got[y * p:y * p + 4 * w]
        for x, c in enumerate(want[y]):
            if c is None:
                continue
            known += 1
            d = max(abs(line[4 * x + 2] - round(c[0] * 255)), abs(line[4 * x + 1] - round(c[1] * 255)), abs(line[4 * x] - round(c[2] * 255)))
            total += d
            over += d > 1
            if d > worst:
                worst, where = d, (x, y)
    check(what, worst <= limit and known > 0.8 * w * h, f"off by {worst} at {where}")
    return f"{known} pixels, largest error {worst}/255, {over} pixels off by more than 1, mean {total / known:.3f}"


def test_model(g, out):
    w, h, us = 512, 320, TIMES[1]
    paper = wallpaper(w, h)
    copy = lambda img: [list(r) for r in img]
    got = compare("wallpaper", g.shot(w, h, us, 0), paper, 1)
    report(f"model, wallpaper from the compute shader: {got}")

    def tiles(solid, behind):
        img = copy(paper)
        term, mon = texels(g.surface(0)), texels(g.surface(1))
        shadow(img, g.quad(0)); shadow(img, g.quad(2))
        window(img, g.quad(3), mon, behind, solid)
        window(img, g.quad(1), term, behind, solid)
        return img

    pic = g.shot(w, h, us, TILES | SOLID)
    report("model, windows without glass (uploads, SDF, shadows, blending): " + compare("solid windows", pic, tiles(True, None), 1))
    cw, ch, faces = g.faces(w, h, us)
    pic = g.shot(w, h, us, ALL)
    scene = tiles(False, blurred(paper))
    behind, img = blurred(scene), copy(scene)
    window(img, g.quad(6), texels(g.surface(2)), behind, False)
    shadow(img, g.quad(4))
    window(img, g.quad(5), cube_client(cw, ch, faces), behind, False)
    report("model, the whole desktop with two blur chains: " + compare("desktop", pic, img, 2))


def test_rays(g):
    """Depth test, index buffer, instances and the second colour target against a ray caster."""
    w, h = 1280, 800
    for us in TIMES:
        t = us / 1e6
        cw, ch, got = g.faces(w, h, us)

        def spin(a, b, size, x, y, z):
            ca, sa, cb, sb = math.cos(a), math.sin(a), math.cos(b), math.sin(b)
            return ((ca, 0, -sa), (sa * sb, cb, ca * sb), (sa * cb, -sb, ca * cb)), size, (x, y, z)
        cubes = [spin(t * .7, .5 + .4 * math.sin(t * .5), 1, 0, 0, 0),
                 spin(-t * 1.7, t * .8, .5, 1.3 * math.cos(t * 1.3), .5 * math.sin(t * .9), 1.3 * math.sin(t * 1.3))]
        local = [([sum(a[k] * (e - c) for k, e, c in zip(range(3), (0, 0, 6), pos)) / size for a in axes], axes, size) for axes, size, pos in cubes]

        def cast(i, j):
            d = (((i + .5) / cw * 2 - 1) * cw / ch / 2.4, (1 - (j + .5) / ch * 2) / 2.4, -1)
            best, number = 1e9, 0
            for n, (o, axes, size) in enumerate(local):
                near, far, face = -1e9, 1e9, 0
                for k in range(3):
                    v = (axes[k][0] * d[0] + axes[k][1] * d[1] + axes[k][2] * d[2]) / size
                    if abs(v) < 1e-12:
                        v = 1e-12
                    a, b = (-1 - o[k]) / v, (1 - o[k]) / v
                    if a > b:
                        a, b = b, a
                    if a > near:
                        near, face = a, (2, 4, 0)[k] + (v > 0)     # entered through the side facing the ray
                    far = min(far, b)
                if near < far and near < best:
                    best, number = near, n * 6 + face + 1
            return number
        want = [bytes(cast(i, j) for i in range(cw)) for j in range(ch)]
        inner = wrong = edges = 0
        for j in range(1, ch - 1):
            for i in range(1, cw - 1):
                v = want[j][i]
                if any(want[j + b][i + a] != v for a in (-1, 0, 1) for b in (-1, 0, 1)):
                    edges += got[j][i] != v
                else:
                    inner += 1
                    wrong += got[j][i] != v
        seen = {v for r in want for v in r}
        check(f"rays at {us}", wrong == 0 and edges < 40 and len(seen) >= 4, f"{wrong} wrong inside, {edges} on edges, faces {sorted(seen)}")
        report(f"rays, t = {t:.2f} s: {inner} pixels show the same cube face as a ray caster ({len(seen) - 1} faces visible), {edges} of the edge pixels differ")


def test_text(g, pic, w, h, us):
    """Read the text back from the picture and compare it with the file the terminal shows."""
    src = open(SOURCE).read()
    rows = re.findall(r"\{0x(..),0x(..),0x(..),0x(..),0x(..)\}", src[src.index("font[95][5]"):src.index("/* Tokyo Night.")])
    glyphs = {tuple(int(v, 16) for v in r): chr(32 + k) for k, r in enumerate(rows)}
    check("font", len(rows) == 95 and len(glyphs) == 95, f"{len(rows)} {len(glyphs)}")
    p, win = pitch_of(w), g.quad(5)["rect"]
    near = lambda x, y: win[0] - 30 < x + 12 and x < win[0] + win[2] + 30 and win[1] - 30 < y + 20 and y < win[1] + win[3] + 40

    def read(q, cols, row, first=0):
        s = ""
        x0, y0 = (int(q["rect"][k] + q["inner"][k]) for k in (0, 1))
        for c in range(first, cols):
            x, y = x0 + c * 12, y0 + row * 20
            if near(x, y):
                break
            at = lambda a, b: pic[(y + b) * p + (x + a) * 4:(y + b) * p + (x + a) * 4 + 3]
            back = at(0, 0)
            bits = tuple(sum((sum(abs(u - v) for u, v in zip(at(1 + 2 * i, 2 + 2 * b), back)) > 90) << b for b in range(8)) for i in range(5))
            s += glyphs.get(bits, "?")
        return s
    _, _, cols, rows, _ = g.surface(0)
    lines, skip, chars = src.split("\n"), us // 1000 // 125, 0
    for r in range(rows - 2):
        got = read(g.quad(1), cols, r)
        want = (f"{skip + r + 1:04d} " + lines[skip + r]).ljust(cols)[:len(got)]
        check(f"terminal line {r}", got == want, f"\n    {got!r}\n    {want!r}")
        chars += len(got.replace(" ", ""))
    _, _, cols, _, _ = g.surface(2)
    clock = read(g.quad(6), cols // 2 + 4, 0, cols // 2 - 4)
    check("clock", clock == f"09:41:{us // 1000000:02d}", clock)
    report(f"text: {chars} characters of the terminal and the bar's clock read back from the framebuffer without an error")


def wait_for(path):
    for _ in range(200):
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


class Server:
    def __init__(self, kind, path, *options):
        self.p = subprocess.Popen([SERVER, "--" + kind, path, *options], stderr=subprocess.PIPE, text=True)
        self.path = path
        line = self.p.stderr.readline()
        check("server starts", "serving" in line, line)

    def stop(self, expect=0):
        if self.p.poll() is None:
            try:
                self.p.wait(5)
            except subprocess.TimeoutExpired:
                self.p.send_signal(signal.SIGTERM)
        err = self.p.communicate(timeout=30)[1]
        check("server exit", self.p.returncode == expect and "GPU error" not in err.replace(", 0 GPU errors", ""), f"{self.p.returncode} {err}")
        check("server removes its socket or ring", not os.path.exists(self.path))
        return err


def program(name, *args):
    r = subprocess.run([os.path.join(OUT, name), *args], capture_output=True, text=True, timeout=120)
    check(f"{name} {args[1]}", r.returncode == 0, f"{r.returncode} {r.stdout} {r.stderr}")
    return r.stdout


def wasm_gfx():
    """All pictures of gfx_test as the Wasm guest makes them, in the format of its native program."""
    g, out = Guest(os.path.join(OUT, "gfx_test.wasm")), b""
    for k in range(len(base.GFX)):
        for naga in (0, 1):
            out += struct.pack("<I", g.call("gfx_case", k, naga)) + g.read(g.call("gfx_image"), g.call("gfx_image_size"))
    g.close()
    return out


def test_socket_and_ring(tmp, shots, gfx):
    w, h = 1920, 1200
    fps = {}
    for kind in ("unix", "ring"):
        for what in ("gfx", "shots", "frames"):
            path, res = os.path.join(tmp, f"{kind}-{what}"), os.path.join(tmp, "result")
            s = Server(kind, path, "--once", "--size", f"{w}x{h}")
            if what == "gfx":
                said = program("gfx_test_mac", f"{kind}:{path}", res)
                check(f"{kind}: shared memory", ("shared memory " + ("right" if kind == "unix" else "none")) in said, said)
                check(f"{kind}: drawing cases equal the Wasm guest's", open(res, "rb").read() == gfx)
            elif what == "shots":
                program("compositor_mac", f"{kind}:{path}", "--shots", res, str(w), str(h))
                check(f"{kind}: desktop equals the Wasm guest's", open(res, "rb").read() == shots)
            else:
                out = program("compositor_mac", f"{kind}:{path}", "--frames", "1000")
                fps[kind] = float(re.search(r"= ([\d.]+) fps", out)[1])
            s.stop()
    report(f"native process: same bytes over the socket and the ring, zero-copy buffers in the shared arena of the socket; offscreen {w}x{h}: socket {fps['unix']:.0f} FPS, ring {fps['ring']:.0f} FPS")


def linux(tmp, *commands, timeout=120):
    r = subprocess.run([HOST, UNKERNEL, "--mount", f"{tmp}:/mnt/gpu", "--cmd", "; ".join(commands), "--timeout", str(timeout)], capture_output=True, text=True, timeout=timeout + 30)
    return r.stdout + r.stderr


def test_linux(tmp, shots, gfx, display):
    if not os.path.exists(HOST):
        subprocess.run(["bash", "tools/build_unkernel.sh"], cwd=ROOT, check=True, capture_output=True)
    if not os.path.exists(UNKERNEL):
        print("  SKIP Linux guest: no unkernel.wasm (set UNKERNEL_WASM)")
        return False
    w, h = 1920, 1200
    for f in ("gfx_test", "compositor"):
        shutil.copy(os.path.join(OUT, f + "_linux"), os.path.join(tmp, f))
    rings = ["gfx-ring", "shots-ring", "frames-ring"] + (["window-ring"] if display else [])
    servers = [Server("ring", os.path.join(tmp, r), "--size", f"{w}x{h}", *(["--window"] if r == "window-ring" else [])) for r in rings]
    run = ["uname -srm", "cd /mnt/gpu", "./gfx_test ring:gfx-ring linux-gfx", f"./compositor ring:shots-ring --shots linux-shots {w} {h}", "./compositor ring:frames-ring --frames 1000"]
    if display:
        run.append("./compositor ring:window-ring --frames 600")
    out = linux(tmp, *run)
    logs = [s.stop() for s in servers]
    read = lambda n: open(os.path.join(tmp, n), "rb").read() if os.path.exists(os.path.join(tmp, n)) else b""
    check("Linux: drawing cases equal the Wasm guest's", read("linux-gfx") == gfx, out[-2000:])
    check("Linux: desktop equals the Wasm guest's", read("linux-shots") == shots, out[-2000:])
    fps = [float(v) for v in re.findall(r"= ([\d.]+) fps", out)]
    check("Linux: both runs finished", len(fps) == len(rings) - 2 and out.count("error 0") == len(fps), out[-2000:])
    kernel = re.search(r"Linux \S+ \S+", out)
    report(f"{kernel[0] if kernel else 'Linux'}, static aarch64 programs over a 9P ring: {len(gfx) // 28} B x 28 drawing cases and 3 desktops, same bytes; offscreen {fps[0]:.0f} FPS at {w}x{h}" if fps else "Linux")
    if display and len(fps) > 1:
        n, paced, shown, glass = re.search(r"(\d+) frames presented at ([\d.]+) fps, (\d+) shown at ([\d.]+) fps", logs[3]).groups()
        check("Linux guest presented every frame", n == "700", logs[3])
        rate_on_display("Linux guest, 1920x1200 window", display, int(shown), float(glass), float(paced))
    return True


def test_hostile_clients(tmp, gfx):
    """The server's input is untrusted: crafted frames, then mutations of a recorded session."""
    path = os.path.join(tmp, "hostile")
    s = Server("unix", path)

    def connect(p=path):
        c = socket.socket(socket.AF_UNIX)
        c.settimeout(20)
        c.connect(p)
        return c

    def frame(op, args=(), payload=b"", flags=0, ret=0, size=None, plen=None):
        n = 16 + 8 * len(args) + len(payload) + 7 & ~7
        f = struct.pack("<IHHII", n if size is None else size, op, flags, ret, len(payload) if plen is None else plen) + struct.pack(f"<{len(args)}Q", *args) + payload
        return f.ljust(n, b"\0")

    def closed(data):
        """Send everything while reading the replies, until the server closes the connection."""
        c, data, size = connect(), memoryview(data), len(data)
        c.setblocking(False)
        if not data:
            c.shutdown(socket.SHUT_WR)
        limit = time.monotonic() + 30
        try:
            while time.monotonic() < limit:
                r, w, _ = select.select([c], [c] if data else [], [], 1)
                if w:
                    data = data[c.send(data[:1 << 18]):]
                    if not data:
                        c.shutdown(socket.SHUT_WR)
                if r and not c.recv(1 << 18):
                    break
            else:
                check("server answers a mutated session", False, f"{size - len(data)} of {size} bytes taken")
        except (ConnectionError, BrokenPipeError, OSError):
            pass
        c.close()
    hello = frame(0xFFFF, (1, 1 << 20), flags=1)
    crafted = [b"", b"\0" * 64, b"\xff" * 4096, frame(0xFFFF, (2, 0)), hello + hello, hello + frame(999), hello + frame(1, size=0), hello + frame(1, size=8),
               hello + frame(3, size=0xFFFFFFF8), hello + frame(3, (1, 0, 0, 4), plen=0xFFFFFFFF), hello[:20], frame(1), hello + frame(0xFFFF, (1, 1 << 62))]
    for c in crafted:
        closed(c)
    check("server survives crafted frames", s.p.poll() is None)

    # the arena: its descriptor cannot shrink it under the server
    c = connect()
    c.sendall(hello)
    msg, fds, _, _ = socket.recv_fds(c, 4096, 4)
    version, _, arena = struct.unpack_from("<IIQ", msg, 16)
    check("arena passed", len(fds) == 1 and version == 1 and arena >= 1 << 20, f"{fds} {arena}")
    try:
        os.ftruncate(fds[0], 0)
        shrunk = os.fstat(fds[0]).st_size < arena
    except OSError:
        shrunk = False
    check("arena cannot be cut short", not shrunk)
    os.close(fds[0])
    c.close()

    # record what gfx_test sends, with a proxy between it and the server
    import threading
    tap, stream = os.path.join(tmp, "tap"), bytearray()
    l = socket.socket(socket.AF_UNIX)
    l.bind(tap)
    l.listen(1)

    def relay():
        a, _ = l.accept()
        b = connect()

        def back():
            while d := b.recv(1 << 20):
                a.sendall(d)
            a.close()
        t = threading.Thread(target=back, daemon=True)
        t.start()
        while d := a.recv(1 << 20):
            stream.extend(d)
            b.sendall(d)
        b.shutdown(socket.SHUT_WR)
        t.join(10)
        b.close()
    t = threading.Thread(target=relay, daemon=True)
    t.start()
    res = os.path.join(tmp, "result")
    program("gfx_test_mac", f"unix:{tap}", res)
    t.join(10)
    check("recorded session", len(stream) > 100000)
    starts, at = [], 0
    while at < len(stream):
        starts.append(at)
        at += struct.unpack_from("<I", stream, at)[0]
    rng, rounds = random.Random(20), 300
    for _ in range(rounds):
        m = bytearray(stream)
        for _ in range(rng.choice([1, 2, 5, 20, 100])):
            # mostly headers and arguments: that is where the handles, sizes and offsets are
            p = rng.choice(starts) + rng.randrange(0, 80) if rng.random() < .9 else rng.randrange(len(m))
            if p < len(m):
                m[p] = rng.choice([0, 1, 0x7F, 0x80, 0xFF, rng.randrange(256), m[p] ^ 1 << rng.randrange(8)])
        closed(bytes(m[:rng.randrange(len(m))] if rng.random() < .2 else m))
        if s.p.poll() is not None:
            break
    check("server survives mutated sessions", s.p.poll() is None, str(s.p.poll()))
    program("gfx_test_mac", f"unix:{path}", res)
    check("server still draws correctly", open(res, "rb").read() == gfx)
    s.p.send_signal(signal.SIGTERM)
    err = s.p.communicate(timeout=30)[1]
    check("server exit after attacks", s.p.returncode == 0, str(s.p.returncode))

    # a ring whose counters lie
    for k, head in enumerate((1 << 23 | 1, 1 << 63, (1 << 64) - 1)):
        r = os.path.join(tmp, f"bad-ring-{k}")
        s = Server("ring", r)
        with open(r, "r+b") as f:
            f.seek(64)
            f.write(struct.pack("<Q", head))
        check("ring with impossible counters refused", "protocol error" in s.stop())
    report(f"hostile clients: {len(crafted)} crafted streams, {rounds} mutations of a {len(stream) >> 10} KiB session ({err.count('protocol error')} connections dropped) and 3 lying rings; the server keeps serving correct pictures")


def test_rate(g):
    """Offscreen throughput, then the display."""
    shim, us = lib.cb_gpu_shim(g.gpu), 0
    for w, h in ((1920, 1200), (3456, 2234)):
        lib.ms_surface_size(shim, w, h)
        for _ in range(20):
            check("warm up", g.call("compositor_frame", us) == 0)
        lib.ms_wait(shim)
        n, t = 1000, time.perf_counter()
        for k in range(n):
            us = k * 8333
            check("frame", g.call("compositor_frame", us) == 0)
        lib.ms_wait(shim)
        dt, s = time.perf_counter() - t, Stats()
        lib.ms_stats(shim, C.byref(s))
        check("no error", g.call("compositor_error") == 0 and s.errors == 0)
        check(f"offscreen {w}x{h} is faster than 120 FPS", n / dt > 120, f"{n / dt:.0f}")
        report(f"Wasm guest offscreen {w}x{h}: {n / dt:.0f} FPS, GPU time {s.gpu_ms:.2f} ms a frame")
    live = lib.cb_gpu_live(g.gpu)
    for k in range(50):
        g.call("compositor_frame", k * 8333)
    check("frames leak nothing", lib.cb_gpu_live(g.gpu) == live, f"{lib.cb_gpu_live(g.gpu)} {live}")


def rate_on_display(who, hz, shown, glass, paced):
    """The display's own times decide. A locked or covered screen shows nothing: then there is only
    the pace at which the layer hands out drawables, and that is not a frame rate on the display."""
    if shown:
        check(f"{who}: rate on the display", glass > 0.98 * hz, f"{glass:.1f} of {hz:.0f}")
        report(f"{who}: {shown} frames shown at {glass:.1f} FPS on the {hz:.0f} Hz display, by its own timestamps")
    else:
        print(f"  NOT MEASURED {who}: the screen is locked or covered, no frame was shown; the layer of the {hz:.0f} Hz display took frames at {paced:.1f} FPS")


def test_display():
    """Returns the display's rate, 0 without one."""
    g = Desktop()
    shim = lib.cb_gpu_shim(g.gpu)
    if lib.ms_window_open(shim, 1920, 1200, b"CleverBox compositor") or not lib.ms_window_refresh(shim):
        print("  NOT MEASURED display: no window server")
        g.close()
        return 0
    hz, start, times = lib.ms_window_refresh(shim), time.perf_counter(), []
    while len(times) < 700 and time.perf_counter() - start < 30:
        r = g.call("compositor_frame", int((time.perf_counter() - start) * 1e6))
        check("frame for the display", r < 2, str(r))
        if r == 0:
            times.append(time.perf_counter())
        lib.ms_window_pump(shim)
    lib.ms_wait(shim)
    time.sleep(0.1)
    s = Stats()
    lib.ms_stats(shim, C.byref(s))
    check("display errors", len(times) == 700 and s.errors == 0 and g.call("compositor_error") == 0)
    rate_on_display("Wasm guest, 1920x1200 window", hz, s.presented, s.steady_fps, 600 / (times[-1] - times[99]))
    g.close()
    return hz


def main():
    out = sys.argv[2] if sys.argv[1:2] == ["--save"] else None
    g = Desktop()
    print(f"GPU: {lib.ms_device_name(lib.cb_gpu_shim(g.gpu)).decode()}")
    w, h = 1920, 1200
    pics = [g.shot(w, h, us) for us in TIMES]
    test_text(g, g.shot(w, h, TIMES[1]), w, h, TIMES[1])
    check("a picture depends on its arguments only", [g.shot(w, h, us) for us in reversed(TIMES)] == pics[::-1])
    report(f"desktop {w}x{h}: sha256 " + " ".join(sha(p) for p in pics))
    if out:
        for us, p in zip(TIMES, pics):
            save(os.path.join(out, f"desktop-{us // 1000}.png"), w, h, p)
    test_model(g, out)
    test_rays(g)
    test_rate(g)
    g.close()
    gfx = wasm_gfx()
    tmp = tempfile.mkdtemp(prefix="cwgpu", dir="/tmp")             # socket paths must be short
    try:
        display = test_display()
        test_socket_and_ring(tmp, b"".join(pics), gfx)
        test_hostile_clients(tmp, gfx)
        test_linux(tmp, b"".join(pics), gfx, display)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"{base.checks - base.failures}/{base.checks} checks passed")
    return 1 if base.failures else 0


if __name__ == "__main__":
    sys.exit(main())
