#!/usr/bin/env python3
"""Differential conformance of the native simd128 / relaxed-simd JITs vs the verified interpreter.

Every call runs on two fresh instances, interpreter and JIT, through `out/jit_test --batch`, which
compares the trap code, every result, linear memory, its size and the globals bit for bit. Modules
are assembled here, so the suite needs no WebAssembly tools and runs unchanged on every host.

  ops       each 0xFD opcode, all ordered pairs of edge vectors (NaN payloads, signed zeros,
            infinities, conversion limits, lane extremes), in memory, register, constant, aliased
            and fused (br_if / if / select / eqz) forms
  lanes     every lane immediate; structured, rotated and random shuffles
  memory    every memory opcode around every bound, with constant and computed addresses
  fuzz      random well-typed programs over v128 and scalar values: control flow carrying v128,
            calls and indirect calls with v128 signatures, globals, bulk memory, register pressure
  kernels   AES-128, ChaCha20, dot products, 4x4 matrix product, image filter and byte search,
            also checked against scalar Python models

--bench times the kernels (interpreter, JIT, and V8 when `node` exists).
Exit status 0 only when there are 0 disagreements and every function was compiled to native code.
"""
import argparse
import json
import os
import platform
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
sys.path.insert(0, HERE)
from simd_table import T as SIMD  # noqa: E402

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1
M128 = (1 << 128) - 1

# ---- assembler --------------------------------------------------------------------------------

TYPES = {"i32": 0x7F, "i64": 0x7E, "f32": 0x7D, "f64": 0x7C, "v128": 0x7B}
SLOTS = {"i32": 1, "i64": 1, "f32": 1, "f64": 1, "v128": 2}

RELAXED = {0x100: ("i8x16.relaxed_swizzle", "bin"), 0x101: ("i32x4.relaxed_trunc_f32x4_s", "un"),
           0x102: ("i32x4.relaxed_trunc_f32x4_u", "un"), 0x103: ("i32x4.relaxed_trunc_f64x2_s_zero", "un"),
           0x104: ("i32x4.relaxed_trunc_f64x2_u_zero", "un"), 0x105: ("f32x4.relaxed_madd", "tern"),
           0x106: ("f32x4.relaxed_nmadd", "tern"), 0x107: ("f64x2.relaxed_madd", "tern"),
           0x108: ("f64x2.relaxed_nmadd", "tern"), 0x109: ("i8x16.relaxed_laneselect", "tern"),
           0x10A: ("i16x8.relaxed_laneselect", "tern"), 0x10B: ("i32x4.relaxed_laneselect", "tern"),
           0x10C: ("i64x2.relaxed_laneselect", "tern"), 0x10D: ("f32x4.relaxed_min", "bin"),
           0x10E: ("f32x4.relaxed_max", "bin"), 0x10F: ("f64x2.relaxed_min", "bin"),
           0x110: ("f64x2.relaxed_max", "bin"), 0x111: ("i16x8.relaxed_q15mulr_s", "bin"),
           0x112: ("i16x8.relaxed_dot_i8x16_i7x16_s", "bin"),
           0x113: ("i32x4.relaxed_dot_i8x16_i7x16_add_s", "tern")}
OPS = dict(SIMD)
for _s, (_n, _k) in RELAXED.items():
    OPS[_s] = dict(name=_n, kind=_k)
SUB = {d["name"]: s for s, d in OPS.items()}


def _scalar_table():
    t = {}
    def run(base, names):
        for k, n in enumerate(names.split()):
            t[n] = base + k
    for ty, base in (("i32", 0x45), ("i64", 0x50)):
        run(base, " ".join(f"{ty}.{c}" for c in "eqz eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u".split()))
    for ty, base in (("f32", 0x5B), ("f64", 0x61)):
        run(base, " ".join(f"{ty}.{c}" for c in "eq ne lt gt le ge".split()))
    ints = "clz ctz popcnt add sub mul div_s div_u rem_s rem_u and or xor shl shr_s shr_u rotl rotr"
    for ty, base in (("i32", 0x67), ("i64", 0x79)):
        run(base, " ".join(f"{ty}.{c}" for c in ints.split()))
    fps = "abs neg ceil floor trunc nearest sqrt add sub mul div min max copysign"
    for ty, base in (("f32", 0x8B), ("f64", 0x99)):
        run(base, " ".join(f"{ty}.{c}" for c in fps.split()))
    run(0xA7, "i32.wrap_i64 i32.trunc_f32_s i32.trunc_f32_u i32.trunc_f64_s i32.trunc_f64_u i64.extend_i32_s "
              "i64.extend_i32_u i64.trunc_f32_s i64.trunc_f32_u i64.trunc_f64_s i64.trunc_f64_u f32.convert_i32_s "
              "f32.convert_i32_u f32.convert_i64_s f32.convert_i64_u f32.demote_f64 f64.convert_i32_s "
              "f64.convert_i32_u f64.convert_i64_s f64.convert_i64_u f64.promote_f32 i32.reinterpret_f32 "
              "i64.reinterpret_f64 f32.reinterpret_i32 f64.reinterpret_i64 i32.extend8_s i32.extend16_s "
              "i64.extend8_s i64.extend16_s i64.extend32_s")
    run(0x00, "unreachable nop")
    t.update({"else": 0x05, "end": 0x0B, "return": 0x0F, "drop": 0x1A, "select": 0x1B})
    return t


SCALAR = _scalar_table()
SCALAR_FP = re.compile(r"\bf(32|64)\.(ceil|floor|trunc|nearest|sqrt|add|sub|mul|div|min|max|demote|promote)")
SAT = {n: k for k, n in enumerate(f"{i}.trunc_sat_{f}_{s}" for i in ("i32", "i64") for f in ("f32", "f64") for s in "su")}
MEM = {n: 0x28 + k for k, n in enumerate(
    "i32.load i64.load f32.load f64.load i32.load8_s i32.load8_u i32.load16_s i32.load16_u i64.load8_s i64.load8_u "
    "i64.load16_s i64.load16_u i64.load32_s i64.load32_u i32.store i64.store f32.store f64.store i32.store8 "
    "i32.store16 i64.store8 i64.store16 i64.store32".split())}


def uleb(n):
    out = bytearray()
    while True:
        b = n & 127
        n >>= 7
        out.append(b | (128 if n else 0))
        if not n:
            return bytes(out)


def sleb(n, bits):
    n &= (1 << bits) - 1
    if n >> (bits - 1):
        n -= 1 << bits
    out = bytearray()
    while True:
        b = n & 127
        n >>= 7
        done = (n == 0 and not b & 64) or (n == -1 and b & 64)
        out.append(b | (0 if done else 128))
        if done:
            return bytes(out)


def vec(items):
    items = list(items)
    return uleb(len(items)) + b"".join(items)


class Module:
    """(params, results, locals, code) functions; code is linear text, one token stream.

    Immediates follow their mnemonic: `local.get 3`, `i32.const -1`, `v128.const 0xHEX128`,
    `v128.load 16` (offset), `v128.load8_lane 16 3` (offset, lane), `i8x16.shuffle l0 .. l15`,
    `block T` / `loop T` / `if T` with T one of `-`, a value type or `@type`."""

    def __init__(self, pages=1, maxpages=2):
        self.types, self.funcs, self.globals, self.table, self.data = [], [], [], [], []
        self.pages, self.maxpages = pages, maxpages

    def type(self, params, results):
        t = (tuple(params), tuple(results))
        if t not in self.types:
            self.types.append(t)
        return self.types.index(t)

    def func(self, name, params, results, locals_, code):
        self.funcs.append((name, self.type(params, results), list(locals_), code))
        return len(self.funcs) - 1

    def asm(self, code):
        out = bytearray()
        tok = iter(code.split())
        num = lambda: int(next(tok), 0)  # noqa: E731
        for t in tok:
            if t in SCALAR:
                out.append(SCALAR[t])
            elif t in ("local.get", "local.set", "local.tee", "global.get", "global.set"):
                out.append({"local.get": 0x20, "local.set": 0x21, "local.tee": 0x22, "global.get": 0x23, "global.set": 0x24}[t])
                out += uleb(num())
            elif t in ("i32.const", "i64.const"):
                w = int(t[1:3])
                out.append(0x41 if w == 32 else 0x42)
                out += sleb(num(), w)
            elif t in ("f32.const", "f64.const"):  # raw bits
                w = int(t[1:3]) // 8
                out.append(0x43 if w == 4 else 0x44)
                out += num().to_bytes(w, "little")
            elif t in ("block", "loop", "if"):
                out.append({"block": 2, "loop": 3, "if": 4}[t])
                b = next(tok)
                out += b"\x40" if b == "-" else sleb(int(b[1:]), 33) if b[0] == "@" else bytes([TYPES[b]])
            elif t in ("br", "br_if", "call"):
                out.append({"br": 0x0C, "br_if": 0x0D, "call": 0x10}[t])
                out += uleb(num())
            elif t == "br_table":
                n = num()
                out.append(0x0E)
                out += uleb(n) + b"".join(uleb(num()) for _ in range(n + 1))
            elif t == "call_indirect":
                out.append(0x11)
                out += uleb(num()) + b"\0"
            elif t == "selectv":
                out += b"\x1c\x01\x7b"
            elif t in ("memory.size", "memory.grow"):
                out += b"\x3f\0" if t == "memory.size" else b"\x40\0"
            elif t in ("memory.copy", "memory.fill"):
                out += b"\xfc\x0a\0\0" if t == "memory.copy" else b"\xfc\x0b\0"
            elif t in ("i64.mul_wide_s", "i64.mul_wide_u"):
                out += b"\xfc\x15" if t.endswith("s") else b"\xfc\x16"
            elif t in SAT:
                out += b"\xfc" + uleb(SAT[t])
            elif t in MEM:
                out.append(MEM[t])
                out += b"\0" + uleb(num())
            elif t in SUB:
                s = SUB[t]
                k = OPS[s]["kind"]
                out += b"\xfd" + uleb(s)
                if k in ("load", "store"):
                    out += b"\0" + uleb(num())
                elif k in ("loadlane", "storelane"):
                    out += b"\0" + uleb(num()) + bytes([num()])
                elif k in ("extract", "replace"):
                    out.append(num())
                elif k == "const":
                    out += (num() & M128).to_bytes(16, "little")
                elif k == "shuffle":
                    out += bytes(num() for _ in range(16))
            else:
                raise ValueError(f"unknown mnemonic {t}")
        return bytes(out)

    def encode(self):
        tys = lambda ts: vec(bytes([TYPES[t]]) for t in ts)  # noqa: E731
        bodies = []
        for _, _, locs, code in self.funcs:
            body = vec(b"\x01" + bytes([TYPES[t]]) for t in locs) + self.asm(code) + b"\x0b"
            bodies.append(uleb(len(body)) + body)
        out = b"\0asm\1\0\0\0"
        def sec(i, b):
            nonlocal out
            out += bytes([i]) + uleb(len(b)) + b
        sec(1, vec(b"\x60" + tys(p) + tys(r) for p, r in self.types))
        sec(3, vec(uleb(f[1]) for f in self.funcs))
        if self.table:
            sec(4, b"\x01\x70\x00" + uleb(len(self.table) + 2))
        sec(5, b"\x01\x01" + uleb(self.pages) + uleb(self.maxpages))
        if self.globals:
            sec(6, vec(bytes([TYPES[t], 1]) + self.asm(init) + b"\x0b" for t, init in self.globals))
        sec(7, vec(vec([bytes([b]) for b in f[0].encode()]) + b"\0" + uleb(i) for i, f in enumerate(self.funcs) if f[0]))
        if self.table:
            sec(9, b"\x01\x00\x41\x00\x0b" + vec(uleb(f) for f in self.table))
        sec(10, vec(bodies))
        if self.data:
            sec(11, vec(b"\0\x41" + sleb(at, 32) + b"\x0b" + uleb(len(d)) + d for at, d in self.data))
        return out


# ---- running ----------------------------------------------------------------------------------

class Tally:
    def __init__(self):
        self.suites, self.failures = {}, []

    def suite(self, name):
        return self.suites.setdefault(name, dict(calls=0, agree=0, native=0, cases=0, status=Counter()))

    def add(self, name, results, cases=1):
        s = self.suite(name)
        for r in results:
            s["calls"] += 1
            s["cases"] += cases
            s["status"][r["status"]] += 1
            s["native"] += r.get("native") == "1"
            if r["ok"]:
                s["agree"] += 1
            else:
                self.failures.append((name, r["wasm"], r["call"], r["line"]))


class Runner:
    def __init__(self, jit_test, td):
        self.jit_test, self.td, self.n = jit_test, td, 0

    def write(self, module, tag):
        self.n += 1
        path = os.path.join(self.td, f"{tag}_{self.n}.wasm")
        with open(path, "wb") as f:
            f.write(module.encode())
        return path

    def run(self, module, calls, tag, keep=False):
        """calls: [(export, [u64 slots], expected results or None)]"""
        path = self.write(module, tag)
        text = "".join(" ".join([e, *map(str, a)]) + "\n" for e, a, _ in calls)
        r = subprocess.run([self.jit_test, "--require-native", "--batch", path], input=text, capture_output=True, text=True)
        lines = [l for l in r.stdout.splitlines() if not l.startswith("batch ")]
        out = []
        for i, (e, a, want) in enumerate(calls):
            line = lines[i] if i < len(lines) else f"<no output: exit {r.returncode} {r.stderr[-300:]}>"
            kv = dict(t.split("=", 1) for t in line.split()[1:] if "=" in t)
            # Agreement on a host error (wrong arity, refused module) would test nothing: only
            # success and the Wasm traps 1..10 count.
            ok = kv.get("match") == "1" and kv.get("status", "?") in {str(k) for k in range(11)}
            if "skip" in kv:
                ok = kv.get("native") == "1"
            got = [int(x) for x in kv.get("res", "").split(",") if x]
            if want is not None and (kv.get("status") != "0" or got != want):
                ok, line = False, f"{line} expected={want}"
            out.append(dict(ok=ok, status=kv.get("status", "?"), native=kv.get("native"), wasm=path, call=f"{e} {a}", line=line))
        if not keep and all(o["ok"] for o in out):
            os.unlink(path)
        return out


# ---- operands ---------------------------------------------------------------------------------

def v(lo, hi):
    return lo | hi << 64


def lanes(w, xs):
    x = 0
    for i, e in enumerate(xs):
        x |= (e & ((1 << w) - 1)) << (w * i)
    return x


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def f64(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


F32 = [0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001, 0xFFA5A5A5,
       0x7FFFFFFF, 1, 0x80000001, 0x007FFFFF, 0x00800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x4F000000, 0xCF000000, 0x4EFFFFFF,
       0xCF000001, 0x4F800000, 0x4F7FFFFF, f32(0.5), f32(-0.5), f32(1.5), f32(2.5), f32(-2.5), f32(8388607.5), f32(16777217)]
F64 = [0, 1 << 63, f64(1), f64(-1), 0x7FF0 << 48, 0xFFF0 << 48, 0x7FF8 << 48, 0xFFF8 << 48, 0x7FF0_0000_0000_0001,
       0xFFF4_5A5A_1234_5678, M64 >> 1, 1, (1 << 63) | 1, 0x000F_FFFF_FFFF_FFFF, 0x7FEF_FFFF_FFFF_FFFF, f64(2147483647),
       f64(2147483648), f64(2147483647.5), f64(-2147483648), f64(-2147483649), f64(-2147483648.9), f64(4294967295),
       f64(4294967295.5), f64(4294967296), f64(-0.5), f64(0.5), f64(2.5), f64(1e300), f64(3.5e38), f64(1e-310),
       f64(9.3e18), f64(1.9e19), f64(16777217), f64(4503599627370495.5)]


def edge_vectors(rng):
    out = [0, M128]
    for w in (8, 16, 32, 64):
        top, n = 1 << (w - 1), 128 // w
        out += [lanes(w, [top] * n), lanes(w, [top - 1] * n), lanes(w, [1] * n),
                lanes(w, [rng.choice([0, 1, top, top - 1, top + 1, -1, -2]) for _ in range(n)])]
    f = F32 + [rng.choice(F32) for _ in range(-len(F32) % 4)]
    out += [lanes(32, f[i:i + 4]) for i in range(0, len(f), 4)]
    out += [lanes(64, F64[i:i + 2]) for i in range(0, len(F64), 2)]
    out += [lanes(8, range(16)), lanes(8, range(15, -1, -1)), lanes(8, [15, 16, 17, 127, 128, 255, 0, 31] * 2)]
    out += [rng.getrandbits(128) for _ in range(3)]
    return out


def slots(ty, x):
    return [x & M64, x >> 64] if ty == "v128" else [x]


def signature(sub):
    """operand types (address excluded) and result type of an opcode."""
    d = OPS[sub]
    k = d["kind"]
    if k in ("un", "bin", "tern"):
        return ["v128"] * {"un": 1, "bin": 2, "tern": 3}[k], "v128"
    if k == "shuffle":
        return ["v128", "v128"], "v128"
    if k == "splat":
        return [d["src"]], "v128"
    if k == "extract":
        return ["v128"], d["ty"]
    if k == "replace":
        return ["v128", d["ty"]], "v128"
    if k == "test":
        return ["v128"], "i32"
    if k == "shift":
        return ["v128", "i32"], "v128"
    if k == "const":
        return [], "v128"
    raise ValueError(k)


def imm(rng, sub):
    d = OPS[sub]
    if d["kind"] == "shuffle":
        return " " + " ".join(str(x) for x in random_shuffle(rng))
    if d["kind"] in ("extract", "replace"):
        return f" {rng.randrange(d['lanes'])}"
    return ""


def random_shuffle(rng):
    k = rng.randrange(6)
    if k == 0:
        return [rng.randrange(32) for _ in range(16)]
    if k == 1:
        return [rng.randrange(16) for _ in range(16)]
    return rng.choice(structured_shuffles())


def structured_shuffles():
    if structured_shuffles.memo:
        return structured_shuffles.memo
    out = []
    for e in (1, 2, 4, 8):
        n = 16 // e
        per = []
        per.append([x for i in range(n // 2) for x in (i, n + i)])
        per.append([x for i in range(n // 2, n) for x in (i, n + i)])
        per.append([2 * i for i in range(n)])
        per.append([2 * i + 1 for i in range(n)])
        per.append([x for i in range(0, n, 2) for x in (i, n + i)])
        per.append([x for i in range(0, n, 2) for x in (i + 1, n + i + 1)])
        for g in (2, 4, 8):
            if g <= n:
                per.append([i - i % g + g - 1 - i % g for i in range(n)])
        per += [[l] * n for l in range(2 * n)]
        per += [[(i + s) % (2 * n) for i in range(n)] for s in range(2 * n)]
        per += [[(i + s) % n for i in range(n)] for s in range(n)]
        per += [[n + (i + s) % n for i in range(n)] for s in range(n)]
        for p in per:
            for q in (p, [(x + n) % (2 * n) for x in p], [x % n for x in p], [x % n + n for x in p]):
                b = [x * e + j for x in q for j in range(e)]
                if b not in out:
                    out.append(b)
    for p in list(out[:40]):  # one lane away from a pattern
        q = list(p)
        q[7] = (q[7] + 5) % 32
        out.append(q)
    structured_shuffles.memo = out
    return out


structured_shuffles.memo = None

STORE = {"i32": "i32.store", "i64": "i64.store", "f32": "f32.store", "f64": "f64.store", "v128": "v128.store"}
LOAD = {t: s.replace("store", "load") for t, s in STORE.items()}
IN, OUT = 4096, 16384


def scalar_edges(ty):
    return {"i32": [0, 1, 7, 8, 15, 16, 31, 32, 33, 63, 64, 65, 127, 128, 255, 0x7FFFFFFF, 0x80000000, M32],
            "i64": [0, 1, M64, 1 << 63, 0x0123456789ABCDEF, 0xFFFFFFFF], "f32": F32, "f64": F64}[ty]


# ---- suites -----------------------------------------------------------------------------------

def suite_ops(run, tally, rng, scale):
    vs = edge_vectors(rng)
    for sub in sorted(OPS):
        kind = OPS[sub]["kind"]
        if kind in ("load", "store", "loadlane", "storelane", "const", "shuffle"):
            continue
        name = OPS[sub]["name"]
        ops, res = signature(sub)
        m = Module(pages=4, maxpages=4)
        m.data.append((IN, b"".join(x.to_bytes(16, "little") for x in vs)))
        tables = {}
        at = IN + 16 * len(vs)
        for t in set(ops) - {"v128"}:
            xs = scalar_edges(t)
            m.data.append((at, b"".join(x.to_bytes(16, "little") for x in xs)))
            tables[t] = (at, len(xs))
            at += 16 * len(xs)
        tables["v128"] = (IN, len(vs))
        im = imm(rng, sub)
        op = name + im
        n0 = tables[ops[0]][1]
        n1 = tables[ops[1]][1] if len(ops) > 1 else 1
        # sweep(): out[i][j] = op(in[i], in[j], in[(i * 7 + j * 3) % n]), all operands from memory.
        idx = ["local.get 0 i32.const 16 i32.mul", "local.get 1 i32.const 16 i32.mul",
               f"local.get 0 i32.const 7 i32.mul local.get 1 i32.const 3 i32.mul i32.add i32.const {len(vs)} i32.rem_u i32.const 16 i32.mul"]
        for tag in ("mem", "loc"):
            if tag == "mem":
                body = " ".join(f"{idx[k]} {LOAD[t]} {tables[t][0]}" for k, t in enumerate(ops)) + f" {op}"
                loc = []
            else:
                body = " ".join(f"{idx[k]} {LOAD[t]} {tables[t][0]} local.set {3 + k}" for k, t in enumerate(ops))
                body += " " + " ".join(f"local.get {3 + k}" for k in range(len(ops))) + f" {op}"
                loc = ops
            code = (f"loop - i32.const 0 local.set 1 loop - local.get 2 {body} {STORE[res]} {OUT} "
                    f"local.get 2 i32.const 16 i32.add local.set 2 "
                    f"local.get 1 i32.const 1 i32.add local.tee 1 i32.const {n1} i32.lt_u br_if 0 end "
                    f"local.get 0 i32.const 1 i32.add local.tee 0 i32.const {n0} i32.lt_u br_if 0 end")
            m.func(tag, [], [], ["i32", "i32", "i32"] + loc, code)
        n = len(ops)
        get = " ".join(f"local.get {k}" for k in range(n))
        m.func("reg", ops, [res], [], f"{get} {op}")
        # The result replaces each operand in turn.
        if res == "v128":
            vk = [k for k, t in enumerate(ops) if t == "v128"]
            if vk:
                m.func("alias", ops, ["v128"] * len(vk), [],
                       " ".join(f"{get} {op} local.set {k}" for k in vk) + " " + " ".join(f"local.get {k}" for k in vk))
                m.func("same", ["v128"] + [t for t in ops if t != "v128"], ["v128"], [],
                       " ".join(f"local.get {0 if t == 'v128' else 1}" for t in ops) + f" {op} local.tee 0")
        if n > 1:
            for c in range(6 if ops[1] == "v128" else len(scalar_edges(ops[1]))):
                x = vs[(sub * 5 + c * 11) % len(vs)] if ops[1] == "v128" else scalar_edges(ops[1])[c]
                rest = " ".join(f"local.get {k - 1}" for k in range(2, n))
                m.func(f"k{c}", [t for k, t in enumerate(ops) if k != 1], [res], [], f"local.get 0 {ops[1]}.const {x} {rest} {op}")
                if c < 6:
                    y = vs[(sub * 3 + c * 7) % len(vs)]
                    g = " ".join(f"local.get {k - 1}" for k in range(1, n))
                    m.func(f"l{c}", ops[1:], [res], [], f"{ops[0]}.const {y} {g} {op}")
        if kind == "test":
            m.func("if", ["v128"], ["i64"], [], f"local.get 0 {op} if i64 i64.const 5 else i64.const 9 end")
            m.func("ifz", ["v128"], ["i64"], [], f"local.get 0 {op} i32.eqz if i64 i64.const 5 else i64.const 9 end")
            m.func("brif", ["v128"], ["v128"], [], f"block v128 local.get 0 local.get 0 {op} br_if 0 v128.not end")
            m.func("brz", ["v128"], ["i32"], [], f"block - local.get 0 {op} i32.eqz br_if 0 i32.const 3 return end i32.const 4")
            m.func("sel", ["v128"], ["i64", "v128"], [], f"i64.const 77 i64.const 99 local.get 0 {op} select "
                                                       f"local.get 0 v128.const {vs[5]} local.get 0 {op} select")
        calls = []
        for name_, t, _, _ in m.funcs:
            params = m.types[t][0]
            if not params:
                calls.append((name_, [], None))
                continue
            for c in range(len(vs) if name_ in ("reg", "if", "brif", "sel") else 6):
                a = []
                for k, p in enumerate(params):
                    pool = vs if p == "v128" else scalar_edges(p)
                    a += slots(p, pool[(c + k * 13 + sub) % len(pool)] if c < len(pool) else rng.choice(pool))
                calls.append((name_, a, None))
        res_ = run.run(m, calls, f"op{sub:x}")
        tally.add("ops", res_[:2], n0 * n1)
        tally.add("ops", res_[2:])


def suite_lanes(run, tally, rng, scale):
    vs = edge_vectors(rng)
    a, b = lanes(8, range(0x10, 0x20)), lanes(8, range(0xA0, 0xB0))
    for sub in sorted(OPS):
        d = OPS[sub]
        if d["kind"] not in ("extract", "replace"):
            continue
        m = Module()
        ops, res = signature(sub)
        for l in range(d["lanes"]):
            get = " ".join(f"local.get {k}" for k in range(len(ops)))
            m.func(f"p{l}", ops, [res], [], f"{get} {d['name']} {l}")
            if d["kind"] == "replace":
                x = SUB[d["name"].replace("replace_lane", "extract_lane" + ("_u" if d["lanes"] > 4 else ""))]
                m.func(f"x{l}", ["v128", "v128"], ["v128"], [], f"local.get 0 local.get 1 {OPS[x]['name']} {d['lanes'] - 1 - l} {d['name']} {l} local.tee 0")
            else:
                m.func(f"s{l}", ["v128"], [res], [res], f"local.get 0 {d['name']} {l} local.set 1 local.get 1")
        calls = []
        for name, t, _, _ in m.funcs:
            for c in range(8):
                args = []
                for k, p in enumerate(m.types[t][0]):
                    args += slots(p, [a, b][k % 2] if p == "v128" and c == 0 else rng.choice(vs if p == "v128" else scalar_edges(p)))
                calls.append((name, args, None))
        tally.add("lanes", run.run(m, calls, "lane"))
    pats = structured_shuffles() + [random_shuffle(rng) for _ in range(200 * scale)]
    for base in range(0, len(pats), 64):
        m = Module()
        calls = []
        for i, p in enumerate(pats[base:base + 64]):
            s = "i8x16.shuffle " + " ".join(map(str, p))
            model = lanes(8, [(v(*slots("v128", a)) | b << 128) >> (8 * x) & 255 for x in p])
            m.func(f"s{i}", ["v128", "v128"], ["v128"], [], f"local.get 0 local.get 1 {s}")
            m.func(f"t{i}", ["v128", "v128"], ["v128", "v128"], ["v128"],
                   f"local.get 0 local.get 1 {s} local.set 1 local.get 0 local.get 0 {s} local.set 2 "
                   f"local.get 2 local.get 1 local.get 0 {s}")
            calls.append((f"s{i}", slots("v128", a) + slots("v128", b), slots("v128", model)))
            calls.append((f"s{i}", slots("v128", rng.getrandbits(128)) + slots("v128", rng.getrandbits(128)), None))
            calls.append((f"t{i}", slots("v128", a) + slots("v128", b), None))
        tally.add("lanes", run.run(m, calls, "shuf"))
    # x * splat(lane), in both operand orders and with the lane source overwritten.
    m, calls = Module(), []
    for w, t, e in ((32, "f32x4", 4), (64, "f64x2", 8)):
        for l in range(32 // e):
            s = "i8x16.shuffle " + " ".join(str(l * e + j) for _ in range(16 // e) for j in range(e))
            m.func(f"m{w}_{l}", ["v128"] * 3, ["v128"], [], f"local.get 0 local.get 1 local.get 2 {s} {t}.mul local.set 1 local.get 1")
            m.func(f"n{w}_{l}", ["v128"] * 3, ["v128"], [], f"local.get 1 local.get 2 {s} local.get 0 {t}.mul local.tee 0")
            for f in ("m", "n"):
                for _ in range(12):
                    calls.append((f"{f}{w}_{l}", [y for _ in range(3) for y in slots("v128", rng.choice(vs))], None))
    tally.add("lanes", run.run(m, calls, "elem"))


def suite_memory(run, tally, rng, scale):
    end = 65536
    for sub in sorted(OPS):
        d = OPS[sub]
        k = d["kind"]
        if k not in ("load", "store", "loadlane", "storelane"):
            continue
        size = {"load": {0: 16}.get(sub, 8 if sub <= 6 or sub == 93 else 1 << d["align"]), "store": 16}.get(k) or 1 << d["align"]
        loads = k in ("load", "loadlane")
        m = Module()
        m.data.append((0, bytes(rng.randrange(256) for _ in range(512))))
        m.data.append((end - 64, bytes(range(128, 192))))
        offs = [0, 1, size, 4095 * size, 4096 * size, 65535, 65536, 0x7FFFFFFF, 0xFFFFFFF0, M32]
        calls = []
        n = d.get("lanes", 1)
        for i, off in enumerate(offs):
            for l in range(n) if n > 1 else [0]:
                im = f"{off} {l}" if k.endswith("lane") else f"{off}"
                val = "local.get 1" if k != "load" else ""
                res = ["v128"] if loads else []
                m.func(f"a{i}_{l}", ["i32", "v128"], res, [], f"local.get 0 {val} {d['name']} {im}")
                for at in ({end - off - size, end - off - size + 1, end - off, 0, 3, M32} if l == 0 else {end - off - size, 5}):
                    calls.append((f"a{i}_{l}", [at & M32] + slots("v128", rng.getrandbits(128)), None))
                if l == 0:
                    for j, at in enumerate((0, 1, end - off - size, end - off - size + 1, M32, 0x80000000)):
                        m.func(f"c{i}_{j}", ["v128"], res, [],
                               f"i32.const {at & M32} {val.replace('1', '0')} {d['name']} {im}")
                        calls.append((f"c{i}_{j}", slots("v128", rng.getrandbits(128)), None))
                    # Two accesses through one address local, which changes in between.
                    tail = "v128.xor" if loads else ""
                    m.func(f"b{i}", ["i32", "v128"], res, [],
                           f"local.get 0 {val} {d['name']} {im} local.get 0 i32.const 3 i32.add local.set 0 local.get 0 {val} {d['name']} {im} {tail}")
                    for at in (0, end - off - size - 3, end - off - size - 2):
                        calls.append((f"b{i}", [at & M32] + slots("v128", rng.getrandbits(128)), None))
        # Partially completed work before the trap must be visible.
        tally.add("memory", run.run(m, calls, "mem"))


NUM = ["i32", "i64", "f32", "f64", "v128"]
BIN_I = "add sub mul and or xor shl shr_s shr_u rotl rotr".split()
CMP_I = "eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u".split()
BIN_F = "add sub mul div min max copysign".split()
UN_F = "abs neg ceil floor trunc nearest sqrt".split()
VEC = {k: [s for s in OPS if OPS[s]["kind"] == k] for k in
       ("un", "bin", "tern", "shift", "test", "splat", "extract", "replace", "load", "store", "loadlane", "storelane", "shuffle")}


class Gen:
    """One random function body over typed locals."""

    def __init__(self, rng, m, sigs, params, results, pool, nglobals):
        self.r, self.m, self.sigs, self.pool = rng, m, sigs, pool
        self.locals = list(params)
        for _ in range(rng.choice([2, 5, 9, 16, 40])):
            self.locals.append(rng.choice(NUM + ["v128"] * 3))
        self.np, self.results, self.globals = len(params), results, nglobals
        self.counters = 0
        self.budget = rng.choice([30, 80, 200, 400])
        self.loop = 0

    def const(self, t):
        r = self.r
        if t == "v128":
            return f"v128.const {r.choice(self.pool)}"
        return f"{t}.const {r.choice(scalar_edges(t)) if r.random() < .7 else r.getrandbits(int(t[1:]))}"

    def addr(self, d):
        r = self.r
        if r.random() < .03:
            return self.expr("i32", d - 1)
        if r.random() < .15:
            return f"i32.const {r.randrange(0, 4096)}"
        return f"{self.expr('i32', d - 1)} i32.const {r.choice([0xFFF, 0x7F8, 0xFF0])} i32.and"

    def off(self):
        r = self.r
        return r.choice([0, 0, 16, r.randrange(256), r.randrange(1 << 15), 65520 if r.random() < .1 else 8])

    def leaf(self, t):
        r = self.r
        own = [i for i, x in enumerate(self.locals) if x == t]
        k = r.random()
        if own and k < .75:
            return f"local.get {r.choice(own)}"
        gs = [i for i, x in enumerate(self.globals) if x == t]
        if gs and k < .85:
            return f"global.get {r.choice(gs)}"
        return self.const(t)

    def expr(self, t, d):
        r = self.r
        self.budget -= 1
        if d <= 0 or self.budget <= 0:
            return self.leaf(t)
        e = lambda u: self.expr(u, d - 1 - (r.random() < .3))  # noqa: E731
        k = r.random()
        if k < .05:
            return f"{e(t)} {e(t)} {self.cond(d - 1)} {'selectv' if t == 'v128' and r.random() < .5 else 'select'}"
        if k < .09:
            return f"{self.cond(d - 1)} if {t} {e(t)} else {e(t)} end"
        if k < .12:
            tail = "v128.not" if t == "v128" else f"drop {self.leaf(t)}"
            return f"block {t} {e(t)} {self.cond(d - 1)} br_if 0 {tail} end"
        if k < .16:
            own = [i for i, x in enumerate(self.locals) if x == t]
            if own:
                return f"{e(t)} local.tee {r.choice(own)}"
        if k < .20 and self.sigs and self.loop < 2:
            c = [i for i, s in enumerate(self.sigs) if s[1] == [t]]
            if c:
                return self.call(r.choice(c), d)
        if t == "v128":
            kind = r.choice(["un", "un", "bin", "bin", "bin", "bin", "bin", "tern", "shift", "splat", "replace", "shuffle", "load", "loadlane"])
            sub = r.choice(VEC[kind])
            n = OPS[sub]["name"]
            if kind == "load":
                return f"{self.addr(d)} {n} {self.off()}"
            if kind == "loadlane":
                return f"{self.addr(d)} {e('v128')} {n} {self.off()} {r.randrange(OPS[sub]['lanes'])}"
            if kind == "shift":
                return f"{e('v128')} {'i32.const ' + str(r.randrange(70)) if r.random() < .6 else e('i32')} {n}"
            return " ".join(e(u) for u in signature(sub)[0]) + f" {n}{imm(r, sub)}"
        if t in ("i32", "i64"):
            if k < .40:
                s = [x for x in VEC["extract"] + VEC["test"] if signature(x)[1] == t]
                sub = r.choice(s)
                return f"{e('v128')} {OPS[sub]['name']}{imm(r, sub)}"
            if k < .50:
                ld = r.choice([x for x in MEM if x.startswith(t + ".load")])
                return f"{self.addr(d)} {ld} {self.off()}"
            if k < .58 and t == "i32":
                return self.cond(d)
            if k < .64:
                return f"{e(t)} {t}.{r.choice(['clz', 'ctz', 'popcnt', 'extend8_s', 'extend16_s'])}"
            if k < .70:
                f = r.choice(["f32", "f64"])
                return f"{e(f)} {t}.trunc_sat_{f}_{r.choice('su')}"
            if k < .72:
                f = r.choice(["f32", "f64"])
                return f"{e(f)} {t}.trunc_{f}_{r.choice('su')}"
            if k < .76:
                return f"{e('i64')} i32.wrap_i64" if t == "i32" else f"{e('i32')} i64.extend_i32_{r.choice('su')}"
            if k < .79:
                return f"{e('f' + t[1:])} {t}.reinterpret_f{t[1:]}"
            if k < .81:
                return f"{e(t)} {e(t)} {t}.{r.choice(['div_s', 'div_u', 'rem_s', 'rem_u'])}"
            return f"{e(t)} {self.const(t) if r.random() < .3 else e(t)} {t}.{r.choice(BIN_I)}"
        if k < .40:
            sub = r.choice([x for x in VEC["extract"] if signature(x)[1] == t])
            return f"{e('v128')} {OPS[sub]['name']}{imm(r, sub)}"
        if k < .48:
            return f"{self.addr(d)} {t}.load {self.off()}"
        if k < .56:
            i = r.choice(["i32", "i64"])
            return f"{e(i)} {t}.convert_{i}_{r.choice('su')}"
        if k < .60:
            return f"{e('f64')} f32.demote_f64" if t == "f32" else f"{e('f32')} f64.promote_f32"
        if k < .63:
            return f"{e('i' + t[1:])} {t}.reinterpret_i{t[1:]}"
        if k < .75:
            return f"{e(t)} {t}.{r.choice(UN_F)}"
        return f"{e(t)} {e(t)} {t}.{r.choice(BIN_F)}"

    def cond(self, d):
        r = self.r
        k = r.random()
        if d <= 0 or self.budget <= 0:
            return f"{self.leaf('i32')} i32.const 1 i32.and"
        if k < .4:
            return f"{self.expr('v128', d - 1)} {OPS[r.choice(VEC['test'])]['name']}" + (" i32.eqz" if r.random() < .4 else "")
        t = r.choice(NUM[:4])
        op = r.choice(CMP_I) if t[0] == "i" else r.choice("eq ne lt gt le ge".split())
        return f"{self.expr(t, d - 1)} {self.const(t) if r.random() < .4 else self.expr(t, d - 1)} {t}.{op}"

    def call(self, i, d):
        ps, rs, f, t = self.sigs[i]
        args = " ".join(self.expr(p, d - 1) for p in ps)
        if f in self.m.table and self.r.random() < .5:
            at = self.m.table.index(f) if self.r.random() < .97 else self.r.randrange(len(self.m.table) + 3)
            return f"{args} i32.const {at} call_indirect {t}"
        return f"{args} call {f}"

    def stmt(self, d):
        r = self.r
        k = r.random()
        if self.budget <= 0:
            k = 0
        if k < .42 or d <= 0:
            x = r.choice([i for i, t in enumerate(self.locals) if t != "i32x"])
            return f"{self.expr(self.locals[x], 3)} local.set {x}"
        if k < .52:
            sub = r.choice(VEC["store"] * 4 + VEC["storelane"])
            n = OPS[sub]
            return f"{self.addr(2)} {self.expr('v128', 3)} {n['name']} {self.off()}" + (f" {r.randrange(n['lanes'])}" if n["kind"] == "storelane" else "")
        if k < .57:
            t = r.choice(NUM[:4])
            st = r.choice([x for x in MEM if x.startswith(t + ".store")])
            return f"{self.addr(2)} {self.expr(t, 2)} {st} {self.off()}"
        if k < .62 and self.globals:
            g = r.randrange(len(self.globals))
            return f"{self.expr(self.globals[g], 2)} global.set {g}"
        body = lambda: " ".join(self.stmt(d - 1) for _ in range(r.randint(1, 4)))  # noqa: E731
        if k < .72:
            return f"{self.cond(2)} if - {body()}" + (f" else {body()}" if r.random() < .5 else "") + " end"
        if k < .80 and self.loop < 2:
            c = len(self.locals)
            self.locals.append("i32x")
            self.loop += 1
            b = body()
            self.loop -= 1
            return (f"i32.const {r.randint(1, 5)} local.set {c} loop - {b} "
                    f"local.get {c} i32.const 1 i32.sub local.tee {c} br_if 0 end")
        if k < .85:
            return f"block - {body()} {self.cond(2)} br_if 0 {body()} end"
        if k < .89:
            n = r.choice([2, 3, 6])
            return (" ".join("block -" for _ in range(3)) + f" {self.expr('i32', 1)} i32.const 7 i32.and br_table {n} "
                    + " ".join(str(r.randrange(3)) for _ in range(n + 1)) + f" end {body()} end {body()} end")
        if k < .92:
            # A v128 and scalars live on the operand stack across a branch target and a call.
            i = self.m.type([], ["v128", "i32", "f64"])
            tail = f"{self.leaf('v128')} {self.leaf('i32')} {self.leaf('f64')}"
            x = [self.r.choice([i_ for i_, t in enumerate(self.locals) if t == u] or [None]) for u in ("f64", "i32", "v128")]
            sink = " ".join("drop" if y is None else f"local.set {y}" for y in x)
            return (f"block @{i} {self.expr('v128', 2)} {self.expr('i32', 2)} {self.expr('f64', 1)} {self.cond(1)} br_if 0 "
                    f"drop drop drop {tail} end {sink}")
        if k < .95 and self.sigs and self.loop < 2:
            i = r.randrange(len(self.sigs))
            return self.call(i, 2) + " drop" * len(self.sigs[i][1])
        if k < .97:
            return f"{self.addr(1)} {self.addr(1)} i32.const {r.randrange(64)} memory.{r.choice(['copy', 'copy', 'fill'])}"
        if k < .98:
            return f"i32.const {r.randrange(3)} memory.grow drop"
        return f"{self.cond(1)} if - {' '.join(self.leaf(t) for t in self.results)} return end"

    def body(self):
        n = self.r.randint(1, 7)
        code = " ".join(self.stmt(3) for _ in range(n))
        # Every local is observable at the end.
        base = 40000
        for i, t in enumerate(self.locals):
            if i < 60 and self.np != len(self.locals):
                t = "i32" if t == "i32x" else t
                code += f" i32.const {base + 16 * i} local.get {i} {STORE[t]} 0"
        for i, t in enumerate(self.globals):
            code += f" i32.const {41000 + 16 * i} global.get {i} {STORE[t]} 0"
        code += " " + " ".join(self.expr(t, 3) for t in self.results)
        return [("i32" if t == "i32x" else t) for t in self.locals[self.np:]], code


def fuzz_module(rng):
    m = Module(pages=1, maxpages=3)
    pool = edge_vectors(rng)
    m.data.append((0, bytes(rng.randrange(256) for _ in range(256))))
    m.data.append((1024, b"".join(x.to_bytes(16, "little") for x in pool)))
    gl = [rng.choice(NUM + ["v128"]) for _ in range(rng.randint(0, 4))]
    m.globals = [(t, f"{t}.const {rng.choice(pool) if t == 'v128' else rng.choice(scalar_edges(t))}") for t in gl]
    sigs = []
    def fits(ts, cap):
        n, out = 0, []
        for t in ts:
            if n + SLOTS[t] <= cap:
                n += SLOTS[t]
                out.append(t)
        return out
    for h in range(rng.randint(0, 3)):
        ps = fits([rng.choice(NUM + ["v128"]) for _ in range(rng.randint(0, 7))], rng.choice([4, 8, 8, 12]))
        rs = [rng.choice(NUM + ["v128"] * 3)] if rng.random() < .8 else fits([rng.choice(NUM) for _ in range(3)], 6)
        g = Gen(rng, m, list(sigs), ps, rs, pool, gl)
        g.budget = min(g.budget, 60)
        locs, code = g.body()
        if platform.machine() in ("x86_64", "AMD64") and not any(t in SUB and t != "v128.const" for t in code.split()) and SCALAR_FP.search(code):
            # The scalar x86_64 compiler keeps the hardware's NaN bits (src/x86_64_fp.clvr), which
            # Wasm permits but the interpreter does not do. One SIMD instruction sends the helper to
            # the compiler under test, whose NaNs are compared bit for bit.
            code = "i32.const 0 i8x16.splat v128.any_true drop " + code
        f = m.func(f"h{h}", ps, rs, locs, code)
        sigs.append((ps, rs, f, m.type(ps, rs)))
        if rng.random() < .6:
            m.table.append(f)
    ps = fits([rng.choice(NUM + ["v128"]) for _ in range(rng.randint(1, 6))], 8)
    rs = fits([rng.choice(NUM + ["v128"]) for _ in range(rng.randint(1, 4))], 8)
    g = Gen(rng, m, sigs, ps, rs, pool, gl)
    locs, code = g.body()
    m.func("main", ps, rs, locs, code)
    calls = []
    for _ in range(4):
        a = []
        for p in ps:
            x = rng.choice(pool if p == "v128" else scalar_edges(p))
            a += slots(p, x if rng.random() < .7 else rng.getrandbits(128 if p == "v128" else int(p[1:])))
        calls.append(("main", a, None))
    return m, calls


def suite_fuzz(run, tally, seed, n):
    for i in range(n):
        m, calls = fuzz_module(random.Random(f"{seed}:{i}"))
        tally.add("fuzz", run.run(m, calls, f"fuzz{i}"))


# ---- calls ------------------------------------------------------------------------------------

def suite_calls(run, tally):
    """Recursion with v128 state up to and past both stack limits, through every kind of call."""
    one = f"v128.const {v(0x3F8000003F800000, 0x7FC00001FF800000):#x}"
    depths = (0, 1, 7, 100, 190, 400, 900, 1022, 1023, 1024, 1025, 3000, 100000)
    for n in (0, 3, 12, 40):  # v128 locals live across the call
        for how in ("direct", "indirect", "scalar"):
            m = Module()
            ps = ["i32", "v128", "f64"]
            t = m.type(ps, ["v128", "f64"])
            # A function without SIMD in between checks the registers both backends preserve.
            via = {"direct": "call 0", "indirect": f"i32.const 0 call_indirect {t}", "scalar": "call 1"}[how]
            body = "local.get 0 i32.eqz if - local.get 1 local.get 2 return end "
            for k in range(n):
                body += f"local.get 1 i32.const {k} i32x4.splat i32x4.add local.set {4 + k} "
            body += (f"local.get 2 f64.const {0x3FF8000000000000:#x} f64.mul local.set 3 "
                     f"local.get 0 i32.const 1 i32.sub local.get 1 {one} f32x4.add local.get 2 local.get 3 f64.add {via} "
                     "local.get 3 f64.sub local.set 3 local.get 1 f32x4.mul ")
            for k in range(n):
                body += f"local.get {4 + k} v128.xor "
            m.func("rec", ps, ["v128", "f64"], ["f64"] + ["v128"] * n, body + "local.get 3")
            m.func("pass", ["i32", "i64", "i64", "f64"], ["i64", "i64", "f64"], [], "local.get 1 local.get 2 local.get 3")
            if how == "scalar":
                m.funcs[1] = ("mid", m.type(["i32", "v128", "f64"], ["v128", "f64"]), ["f64"],
                              "local.get 2 local.get 2 f64.mul local.set 3 local.get 0 local.get 1 local.get 2 call 0 local.get 3 f64.add")
            m.table = [0]
            lo, hi = 0x3F800000C0000000, 0x7F8000003E99999A
            calls = [("rec", [d, lo, hi, 0x3FF0000000000000], None) for d in depths]
            tally.add("calls", run.run(m, calls, f"calls_{how}{n}"))
    # Operands whose last read precedes a call that overwrites every caller-saved register.
    for n in (1, 5, 12, 20):
        for what in ("direct", "indirect", "grow", "fill"):
            m = Module()
            tys = [("v128", "f32", "f64")[k % 3] for k in range(n)]
            dirty = "".join(f"local.get 0 f32x4.splat i32.const {k} i32x4.splat i32x4.add local.set {k + 1} " for k in range(30))
            m.func("clobber", ["f32"], ["f32"], ["v128"] * 30, dirty + "local.get 1 " + "".join(f"local.get {k + 1} v128.xor " for k in range(1, 30))
                   + "f32x4.extract_lane 1")
            t = m.type(["f32"], ["f32"])
            call = {"direct": "call 0 drop", "indirect": f"i32.const 0 call_indirect {t} drop", "grow": "drop i32.const 0 memory.grow drop",
                    "fill": "drop i32.const 64 i32.const 7 i32.const 64 memory.fill"}[what]
            init = "".join(f"local.get {k} {op} local.set {k} " for k, op in
                           ((k, {"v128": "v128.not", "f32": "f32.neg", "f64": "f64.neg"}[ty]) for k, ty in enumerate(tys)))
            m.func("main", tys, ["v128"], ["v128"], init + " ".join(f"local.get {k}" for k in range(n))
                   + f" f32.const 0x3FC00000 {call} " + "".join(
                       {"v128": "", "f32": "f32x4.splat ", "f64": "f64x2.splat "}[ty] + f"local.get {n} v128.xor local.set {n} " for ty in reversed(tys))
                   + f"local.get {n}")
            m.table = [0]
            args = []
            for k, ty in enumerate(tys):
                args += slots(ty, (0x9E3779B97F4A7C15F39CC0605CEDC834 * (2 * k + 1)) & ((1 << {"v128": 128, "f32": 32, "f64": 64}[ty]) - 1))
            tally.add("calls", run.run(m, [("main", args, None)], f"pending_{what}{n}"))


def suite_state(run, tally):
    """Interactions the fuzzer found: a v128 in a pinned global, and NaNs that x86_64 canonicalises
    late, next to values held in scratch registers."""
    nan = {"f32x4": 0xFFC00001_7FA00000_FFFFFFFF_7F800001, "f64x2": 0xFFF8000000000001_7FF0000000000001}
    # Only the mask changes. The third operand must keep the bitselect
    # inside the loop even when the first two operands can be hoisted.
    for op in ("v128.bitselect", "i8x16.relaxed_laneselect"):
        m = Module()
        m.func("main", ["v128", "v128", "i32"], ["v128"], ["v128"],
               f"loop - local.get 0 local.get 1 local.get 2 i32x4.splat {op} local.set 3 "
               "local.get 2 i32.const 1 i32.sub local.tee 2 br_if 0 end local.get 3")
        calls = [("main", [M64, M64, 0, 0, n], None) for n in (1, 3, 10, 255)]
        tally.add("state", run.run(m, calls, f"mask_loop_{op}"))
    # Scalar arithmetic and packed arithmetic use different NaN masks.
    # A scalar global is a full 64-bit slot, even when its payload is f32.
    m = Module()
    m.globals = [("f32", "f32.const 0")]
    m.func("main", ["v128", "f32"], ["v128"], [],
           "local.get 1 f32.sqrt global.set 0 local.get 0 f32x4.sqrt")
    tally.add("state", run.run(m, [("main", slots("v128", nan["f32x4"]) + [v], None)
                                   for v in (0, 0x40800000, 0x80000000, 0xBF800000, 0xFFC00001)], "packed_scalar_masks"))
    # A two-constant scalar comparison needs an additional FP temporary.
    # Both halves of the surrounding live vector must survive it.
    m = Module()
    m.func("main", ["i32"], ["v128"], ["v128"],
           "local.get 0 i32x4.splat local.set 1 f64.const 1 f64.const 2 f64.lt "
           "if - local.get 1 return end v128.const 0")
    tally.add("state", run.run(m, [("main", [v], None) for v in (3, 0x80000000, M32)], "live_vector"))
    # The i32 is in slot four. Counting logical parameters would instead
    # truncate the low word of the second vector, loaded from a global.
    for indirect in (False, True):
        m = Module()
        m.globals = [("v128", "v128.const 0x7fffffffedcba987abcdef0012345678")]
        ps = ["v128", "v128", "i32"]
        t = m.type(ps, ["v128"])
        h = m.func("h", ps, ["v128"], [], "local.get 0 local.get 1 local.get 2 selectv")
        m.table.append(h)
        call = f"i32.const 0 call_indirect {t}" if indirect else f"call {h}"
        m.func("main", ["v128", "i32"], ["v128"], [],
               f"local.get 0 global.get 0 local.get 1 {call} global.get 0 v128.or")
        tally.add("state", run.run(m, [("main", [0, 0, k], None) for k in (0, 1)], f"vector_arg_mask_{indirect}"))
    # Global 0 is pinned to a register once a module writes it often enough.
    for ty, get in (("v128", "global.get 0"), ("i64", "global.get 0 i64x2.splat")):
        m = Module()
        m.globals = [(ty, f"{ty}.const 81985529216486895"), ("v128", "v128.const 7")]
        bump = {"v128": "global.get 0 local.get 0 i64x2.add global.set 0 ", "i64": "global.get 0 local.get 0 i64x2.extract_lane 0 i64.add global.set 0 "}[ty]
        h = m.func("h", ["v128"], ["v128"], [], bump * 3 + get)
        m.func("main", ["v128"], ["v128"], ["i32"], f"loop - {bump}local.get 0 call {h} global.set 1 {bump}"
               "local.get 1 i32.const 1 i32.add local.tee 1 i32.const 9 i32.lt_u br_if 0 end global.get 1 " + get + " i64x2.add")
        tally.add("state", run.run(m, [("main", slots("v128", v), None) for v in (1, 1 << 64, (1 << 127) | 0xFFFFFFFF)], f"pinned_{ty}"))
    for shape, f in (("f32x4", "f32"), ("f64x2", "f64")):
        i = "i32" if f == "f32" else "i64"
        one, two, three = (0x3FC00000, 0x40200000, 0x40600000) if f == "f32" else (0x3FF8 << 48, 0x4004 << 48, 0x400C << 48)
        lazy = f"local.get 0 {shape}.sqrt local.set 2 "
        last = f"local.get 2 {shape}.extract_lane 0"
        bodies = {
            # The second argument is canonicalised while the first is already in xmm1.
            "args": ([f], f"{f}.const {one} {f}.const {two} local.get 2 {shape}.extract_lane 1 {f}.const {three} {last} call 0"),
            "results": ([f, f, "v128", f], f"{f}.const {one} {f}.const {two} local.get 2 {last}"),
            "select": (["v128"] * 2, "local.get 2 local.get 1 local.get 0 v128.any_true selectv local.get 2"),
            "div": ([i, "v128"], f"{last} {i}.reinterpret_{f} local.get 2 {shape}.extract_lane 1 {i}.reinterpret_{f} {i}.div_u local.get 2"),
        }
        if f == "f64":
            bodies["mul_wide"] = (["i64", "i64"], f"{last} i64.reinterpret_f64 local.get 2 f64x2.extract_lane 1 i64.reinterpret_f64 i64.mul_wide_u")
        # Every destination below evicts a lazy temporary; `filler` also empties the literal pool.
        many = f"local.get 0 {shape}.sqrt " * 9
        for k, op in enumerate(("i8x16.shl", "i8x16.shr_s", "i16x8.shr_u", "i64x2.shr_s")):
            bodies[f"shift{k}"] = (["v128"], many + f"local.get 1 local.get 1 i32x4.extract_lane 0 {op} " + "v128.xor " * 9)
        bodies["pick"] = (["v128"], many + "local.get 0 local.get 1 local.get 1 v128.any_true selectv " + "v128.xor " * 9)
        for what, (rs, body) in bodies.items():
            for filler in (0, 1100):
                m = Module()
                m.func("h", [f] * 5, [f], [], "".join(f"local.get {k} " for k in range(5)) + f"{f}.add {f}.add {f}.add {f}.add")
                fill = "".join(f"local.get 1 v128.const {k * 0x0101010101010101 + 3} v128.xor local.set 1 " for k in range(filler))
                m.func("main", ["v128", "v128"], rs, ["v128"], fill + lazy + body)
                calls = [("main", slots("v128", a) + slots("v128", b), None) for a in (nan[shape], 0x40800000_41100000_C0800000_3F800000) for b in (0, 5, 1 << 127)]
                tally.add("state", run.run(m, calls, f"{what}_{shape}_{filler}"))


# ---- kernels ----------------------------------------------------------------------------------

def rotl32(x, n):
    return (x << n | x >> (32 - n)) & M32


def kernel_chacha():
    """ChaCha20 block function (RFC 8439): returns state after `n` chained blocks."""
    def rot(x, n):
        if n == 16:
            return f"local.get {x} local.get {x} i8x16.shuffle 2 3 0 1 6 7 4 5 10 11 8 9 14 15 12 13 local.set {x}"
        if n == 8:
            return f"local.get {x} local.get {x} i8x16.shuffle 3 0 1 2 7 4 5 6 11 8 9 10 15 12 13 14 local.set {x}"
        return (f"local.get {x} i32.const {n} i32x4.shl local.get {x} i32.const {32 - n} i32x4.shr_u v128.or local.set {x}")
    def qr(a, b, c, d):
        s = ""
        for x, y, z, n in ((a, b, d, 16), (c, d, b, 12), (a, b, d, 8), (c, d, b, 7)):
            s += f" local.get {x} local.get {y} i32x4.add local.tee {x} local.get {z} v128.xor local.set {z} {rot(z, n)}"
        return s
    def words(x, k):
        o = [(4 * ((i + k) % 4) + j) for i in range(4) for j in range(4)]
        return f" local.get {x} local.get {x} i8x16.shuffle {' '.join(map(str, o))} local.set {x}"
    a, b, c, d = 2, 3, 4, 5
    rounds = qr(a, b, c, d) + words(b, 1) + words(c, 2) + words(d, 3) + qr(a, b, c, d) + words(b, 3) + words(c, 2) + words(d, 1)
    body = " ".join(f"i32.const 0 v128.load {16 * k} local.tee {2 + k} local.set {6 + k}" for k in range(4))
    body += f" loop - i32.const 10 local.set 1 loop - {rounds} local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0 end "
    body += " ".join(f"local.get {2 + k} local.get {6 + k} i32x4.add local.tee {2 + k} local.set {6 + k}" for k in range(4))
    body += " local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end " + " ".join(f"local.get {2 + k}" for k in range(4))
    m = Module()
    state = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574] + [int.from_bytes(bytes(range(4 * i, 4 * i + 4)), "little") for i in range(8)] \
        + [1, 0x09000000, 0x4A000000, 0]
    m.data.append((0, struct.pack("<16I", *state)))
    m.func("run", ["i32"], ["v128"] * 4, ["i32"] + ["v128"] * 8, body)
    def model(n):
        s = list(state)
        for _ in range(n):
            x = list(s)
            for _ in range(10):
                for q in ((0, 4, 8, 12), (1, 5, 9, 13), (2, 6, 10, 14), (3, 7, 11, 15),
                          (0, 5, 10, 15), (1, 6, 11, 12), (2, 7, 8, 13), (3, 4, 9, 14)):
                    i, j, k, l = q
                    for p, r, t, n_ in ((i, j, l, 16), (k, l, j, 12), (i, j, l, 8), (k, l, j, 7)):
                        x[p] = (x[p] + x[r]) & M32
                        x[t] = rotl32(x[t] ^ x[p], n_)
            s = [(p + q) & M32 for p, q in zip(x, s)]
        return [s[2 * i] | s[2 * i + 1] << 32 for i in range(8)]
    assert model(1)[0] == 0x15593BD1E4E7F110  # RFC 8439, section 2.3.2
    return m, model, 2000


def aes_tables():
    p = q = 1
    sbox = [0x63] * 256
    while True:
        p = (p ^ (p << 1) ^ (0x11B if p & 0x80 else 0)) & 0xFF
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xFF
        if q & 0x80:
            q ^= 0x09
        x = q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4)
        sbox[p] = (x ^ 0x63) & 0xFF
        if p == 1:
            return sbox


def kernel_aes():
    """AES-128 (FIPS 197) with the S-box as sixteen swizzles; CBC-style chained blocks."""
    sbox = aes_tables()
    key = bytes(range(16))
    w = [key[4 * i:4 * i + 4] for i in range(4)]
    rc = 1
    for i in range(4, 44):
        t = w[-1]
        if i % 4 == 0:
            t = bytes(sbox[b] for b in t[1:] + t[:1])
            t = bytes([t[0] ^ rc]) + t[1:]
            rc = (rc << 1 ^ (0x11B if rc & 0x80 else 0)) & 0xFF
        w.append(bytes(x ^ y for x, y in zip(w[i - 4], t)))
    keys = b"".join(w)
    m = Module()
    m.data.append((0, bytes(sbox)))
    m.data.append((256, keys))
    m.data.append((512, bytes(0x11 * i for i in range(16))))
    x, s, r = 1, 2, 3
    sub = f"v128.const 0 local.set {s} local.get {x} local.set {r}"
    for i in range(16):
        sub += (f" i32.const {16 * i} v128.load 0 local.get {r} i8x16.swizzle local.get {s} v128.or local.set {s}"
                + (f" local.get {r} v128.const {lanes(8, [16] * 16)} i8x16.sub local.set {r}" if i < 15 else ""))
    shift = f"local.get {s} v128.const {lanes(8, [(i + 4 * (i % 4)) % 16 for i in range(16)])} i8x16.swizzle local.set {x}"
    def rot(n):
        return f"local.get {x} local.get {x} i8x16.shuffle " + " ".join(str(i - i % 4 + (i + n) % 4) for i in range(16))
    # mix = xtime(x ^ rot1 x) ^ rot1 x ^ rot2 x ^ rot3 x
    mix = (f"local.get {x} {rot(1)} local.tee {s} v128.xor local.tee {r} i32.const 1 i8x16.shl local.get {r} i32.const 7 i8x16.shr_s "
           f"v128.const {lanes(8, [0x1B] * 16)} v128.and v128.xor local.get {s} v128.xor {rot(2)} v128.xor {rot(3)} v128.xor local.set {x}")
    ark = f"local.get {x} local.get 4 v128.load 256 v128.xor local.set {x}"
    body = (f"i32.const 512 v128.load 0 local.set {x} loop - i32.const 0 local.set 4 {ark} i32.const 16 local.set 4 "
            f"loop - {sub} {shift} {mix} {ark} local.get 4 i32.const 16 i32.add local.tee 4 i32.const 160 i32.lt_u br_if 0 end "
            f"{sub} {shift} {ark} local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get {x}")
    m.func("run", ["i32"], ["v128"], ["v128", "v128", "v128", "i32"], body)
    xt = lambda b: (b << 1 ^ (0x11B if b & 0x80 else 0)) & 0xFF  # noqa: E731
    def model(n):
        st = bytes(0x11 * i for i in range(16))
        for _ in range(n):
            st = bytes(p ^ q for p, q in zip(st, keys[:16]))
            for rnd in range(1, 11):
                st = bytes(sbox[st[(i + 4 * (i % 4)) % 16]] for i in range(16))
                if rnd < 10:
                    c = []
                    for i in range(0, 16, 4):
                        a = st[i:i + 4]
                        c += [xt(a[j]) ^ xt(a[(j + 1) % 4]) ^ a[(j + 1) % 4] ^ a[(j + 2) % 4] ^ a[(j + 3) % 4] for j in range(4)]
                    st = bytes(c)
                st = bytes(p ^ q for p, q in zip(st, keys[16 * rnd:]))
        if n == 1:
            assert st.hex() == "69c4e0d86a7b0430d8cdb78070b4c55a"
        return list(struct.unpack("<2Q", st))
    return m, model, 1000


def repeat(body, outer="local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0"):
    return f"loop - {body} {outer} end"


def kernel_dot_i16():
    rng = random.Random(1)
    a, b = [[rng.randrange(-32768, 32768) for _ in range(1024)] for _ in range(2)]
    m = Module()
    m.data += [(0, struct.pack("<1024h", *a)), (2048, struct.pack("<1024h", *b))]
    body = repeat("i32.const 0 local.set 1 loop - local.get 2 local.get 1 v128.load 0 local.get 1 v128.load 2048 i32x4.dot_i16x8_s i32x4.add "
                  "local.get 1 v128.load 16 local.get 1 v128.load 2064 i32x4.dot_i16x8_s i32x4.add local.set 2 "
                  "local.get 1 i32.const 32 i32.add local.tee 1 i32.const 2048 i32.lt_u br_if 0 end")
    hsum = " i32.add ".join(f"local.get 2 i32x4.extract_lane {i}" for i in range(4)).split(" i32.add ")
    m.func("run", ["i32"], ["i32"], ["i32", "v128"], body + " " + hsum[0] + "".join(f" {h} i32.add" for h in hsum[1:]))
    return m, lambda n: [n * sum(x * y for x, y in zip(a, b)) & M32], 1000


def kernel_dot_f32():
    rng = random.Random(2)
    a, b = [[rng.randrange(-64, 64) / 4 for _ in range(1024)] for _ in range(2)]  # exact in f32
    m = Module()
    m.data += [(0, struct.pack("<1024f", *a)), (4096, struct.pack("<1024f", *b))]
    body = repeat("v128.const 0 local.set 2 i32.const 0 local.set 1 loop - local.get 1 v128.load 0 local.get 1 v128.load 4096 "
                  "local.get 2 f32x4.relaxed_madd local.set 2 local.get 1 i32.const 16 i32.add local.tee 1 i32.const 4096 i32.lt_u br_if 0 end")
    hsum = "local.get 2 f32x4.extract_lane 0" + "".join(f" local.get 2 f32x4.extract_lane {i} f32.add" for i in (1, 2, 3))
    m.func("run", ["i32"], ["f32"], ["i32", "v128"], body + " " + hsum)
    return m, lambda n: [f32(sum(x * y for x, y in zip(a, b)))], 1000


def kernel_matrix():
    """C = A * B for 4x4 f32 matrices (columns), repeated over 16 pairs."""
    rng = random.Random(3)
    a = [rng.randrange(-32, 32) / 2 for _ in range(16)]
    bs = [[rng.randrange(-32, 32) / 2 for _ in range(16)] for _ in range(16)]
    m = Module()
    m.data += [(0, struct.pack("<16f", *a)), (64, b"".join(struct.pack("<16f", *b) for b in bs))]
    col = []
    for c in range(4):
        s = f"local.get 1 v128.load {64 + 16 * c} local.set 6"
        for k in range(4):
            l = " ".join(str(4 * k + j) for _ in range(4) for j in range(4))
            s += f" local.get {2 + k} local.get 6 local.get 6 i8x16.shuffle {l} f32x4.mul" + (" f32x4.add" if k else "")
        col.append(f"{s.replace('local.set 6', 'local.set 6', 1)} local.set {7 + c} local.get 1 local.get {7 + c} v128.store {2048 + 16 * c}")
    body = " ".join(f"i32.const 0 v128.load {16 * k} local.set {2 + k}" for k in range(4)) + " "
    body += repeat("i32.const 0 local.set 1 loop - " + " ".join(col) +
                   " local.get 1 i32.const 64 i32.add local.tee 1 i32.const 1024 i32.lt_u br_if 0 end")
    m.func("run", ["i32"], ["v128"] * 4, ["i32"] + ["v128"] * 9, body + " " + " ".join(f"local.get {7 + c}" for c in range(4)))
    def model(n):
        out = [sum(a[4 * k + r] * bs[15][4 * c + k] for k in range(4)) for c in range(4) for r in range(4)]
        return list(struct.unpack("<8Q", struct.pack("<16f", *out)))
    return m, model, 2000


def kernel_filter():
    """3x3 sharpen (9c - sum of 3x3 block, saturated) of a 256x64 grey image, then a byte checksum."""
    rng = random.Random(4)
    w, h = 256, 64
    img = bytes(rng.randrange(256) if rng.random() < .5 else 200 for _ in range(w * h))
    m = Module()
    m.data.append((0, img))
    row = 2 * w
    def half(lo):
        ext = f"i16x8.extend_{lo}_i8x16_u"
        s = " ".join(f"local.get 1 v128.load {o} {ext}" + (" i16x8.add" if k else "") for k, o in enumerate(
            (0, 1, 2, w, w + 1, w + 2, 2 * w, 2 * w + 1, 2 * w + 2)))
        return f"local.get 1 v128.load {w + 1} {ext} i32.const 9 i16x8.splat i16x8.mul {s} i16x8.sub"
    body = repeat("i32.const 0 local.set 1 loop - "
                  f"local.get 1 {half('low')} {half('high')} i8x16.narrow_i16x8_u local.tee 3 v128.store 20480 "
                  "local.get 2 local.get 3 i16x8.extadd_pairwise_i8x16_u i32x4.extadd_pairwise_i16x8_u i32x4.add local.set 2 "
                  f"local.get 1 i32.const 16 i32.add local.tee 1 i32.const {w * (h - 2) - 16} i32.lt_u br_if 0 end")
    m.func("run", ["i32"], ["v128"], ["i32", "v128", "v128"], body + " local.get 2")
    def model(n):
        acc = [0] * 4
        for i in range(w * (h - 2) - 16):
            s = sum(img[i + o] for o in (0, 1, 2, w, w + 1, w + 2, row, row + 1, row + 2))
            acc[i % 16 // 4] += min(255, max(0, 9 * img[i + w + 1] - s))
        acc = [x * n & M32 for x in acc]
        return [acc[0] | acc[1] << 32, acc[2] | acc[3] << 32]
    return m, model, 200


def kernel_search():
    """Count newline bytes and find the last one, 32 KiB (compare, bitmask, popcnt, clz)."""
    rng = random.Random(5)
    buf = bytes(10 if rng.random() < .02 else rng.randrange(32, 127) for _ in range(32768))
    m = Module()
    m.data.append((0, buf))
    body = repeat("i32.const 0 local.set 1 i32.const 0 local.set 3 loop - local.get 1 v128.load 0 i32.const 10 i8x16.splat i8x16.eq local.tee 4 v128.any_true "
                  "if - local.get 4 i8x16.bitmask local.tee 2 i32.popcnt local.get 3 i32.add local.set 3 "
                  "local.get 1 i32.const 31 local.get 2 i32.clz i32.sub i32.add local.set 5 end "
                  "local.get 1 i32.const 16 i32.add local.tee 1 i32.const 32768 i32.lt_u br_if 0 end")
    m.func("run", ["i32"], ["i32", "i32"], ["i32", "i32", "i32", "v128", "i32"], body + " local.get 3 local.get 5")
    return m, lambda n: [buf.count(10), buf.rindex(10)], 100


KERNELS = {"chacha20": kernel_chacha, "aes128": kernel_aes, "dot_i16": kernel_dot_i16, "dot_f32": kernel_dot_f32,
           "matrix4x4": kernel_matrix, "sharpen3x3": kernel_filter, "memchr": kernel_search}


def suite_kernels(run, tally):
    for name, make in KERNELS.items():
        m, model, _ = make()
        tally.add("kernels", run.run(m, [("run", [n], model(n)) for n in (1, 2, 5)], name))


V8_JS = r"""
const fs = require('fs');
const [,, path, n, rounds] = process.argv;
(async () => {
  const { instance } = await WebAssembly.instantiate(fs.readFileSync(path));
  const g = instance.exports.run;
  for (let t = performance.now(); performance.now() - t < 400;) g(+n);
  const ts = [];
  for (let i = 0; i < +rounds; i++) { const t = performance.now(); g(+n); ts.push((performance.now() - t) * 1000); }
  ts.sort((a, b) => a - b);
  console.log(ts[ts.length >> 1]);
})();
"""


def v8_module(m):
    """The kernel behind an export JavaScript can call: run(n) without v128 results."""
    f = len(m.funcs) - 1
    res = m.types[m.funcs[f][1]][1]
    m.funcs[f] = ("",) + m.funcs[f][1:]
    m.func("run", ["i32"], [], [], f"local.get 0 call {f}" + " drop" * len(res))
    return m


def bench(run, iters):
    node = shutil.which("node")
    rows = []
    for name, make in KERNELS.items():
        m, _, n = make()
        path = run.write(m, name)
        r = subprocess.run([run.jit_test, "--iters", str(iters), "--fuel", str(1 << 40), path, "run", str(n)], capture_output=True, text=True)
        kv = dict(t.split("=", 1) for t in r.stdout.split() if "=" in t)
        row = dict(kernel=name, n=n, interp_us=float(kv["interp_us"]), jit_us=float(kv["jit_us"]), match=kv["match"])
        if node:
            js = os.path.join(run.td, "v8.js")
            with open(js, "w") as f:
                f.write(V8_JS)
            p = run.write(v8_module(make()[0]), name + "_v8")
            q = subprocess.run([node, "--no-liftoff", js, p, str(n), str(max(iters, 15))], capture_output=True, text=True)
            row["v8_us"] = float(q.stdout) if q.returncode == 0 else None
        rows.append(row)
    print(f"{'kernel':12s} {'interp us':>12s} {'jit us':>10s} {'speedup':>8s} {'V8 us':>10s} {'V8/jit':>7s}")
    for r in rows:
        v8 = r.get("v8_us")
        print(f"{r['kernel']:12s} {r['interp_us']:12.1f} {r['jit_us']:10.2f} {r['interp_us'] / r['jit_us']:7.1f}x "
              + (f"{v8:10.2f} {v8 / r['jit_us']:6.2f}x" if v8 else f"{'-':>10s} {'-':>7s}") + ("" if r["match"] == "1" else "  MISMATCH"))
    return rows


def main():
    x86 = platform.machine() in ("x86_64", "AMD64")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test_x86_64" if x86 else "jit_test"))
    ap.add_argument("--fuzz", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=20261216)
    ap.add_argument("--scale", type=int, default=1, help="multiplier for the random shuffles")
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", default="", help="directory that keeps the modules of disagreeing calls")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--iters", type=int, default=15)
    ap.add_argument("--json", default="")
    args = ap.parse_args()
    tally, rows = Tally(), None
    with tempfile.TemporaryDirectory(prefix="cw-simd-") as td:
        if args.keep:
            td = args.keep
            os.makedirs(td, exist_ok=True)
        run = Runner(args.jit_test, td)
        rng = random.Random(args.seed)
        for name, go in (("ops", lambda: suite_ops(run, tally, rng, args.scale)), ("lanes", lambda: suite_lanes(run, tally, rng, args.scale)),
                         ("memory", lambda: suite_memory(run, tally, rng, args.scale)),
                         ("calls", lambda: suite_calls(run, tally)), ("state", lambda: suite_state(run, tally)),
                         ("fuzz", lambda: suite_fuzz(run, tally, args.seed, args.fuzz)), ("kernels", lambda: suite_kernels(run, tally))):
            if not args.only or name in args.only.split(","):
                go()
        if args.bench:
            rows = bench(run, args.iters)
    total = sum(s["calls"] for s in tally.suites.values())
    agree = sum(s["agree"] for s in tally.suites.values())
    cases = sum(s["cases"] for s in tally.suites.values())
    print(f"=== simd128 JIT ({platform.machine()}) vs verified interpreter: status, results, memory, globals ===")
    for name, s in tally.suites.items():
        hist = " ".join(f"{k}:{c}" for k, c in sorted(s["status"].items()))
        print(f"  {name:8s} calls={s['calls']:6d} cases={s['cases']:7d} agree={s['agree']:6d} native={s['native']:6d} status[{hist}]")
    print(f"  TOTAL    calls={total} cases={cases} disagreements={total - agree}")
    for f in tally.failures[:20]:
        print(f"  [DISAGREE] {f[0]} {f[1]} {f[2]}\n      {f[3]}")
    if args.json:
        with open(args.json, "w") as f:
            json.dump(dict(machine=platform.machine(), suites=tally.suites, total=total, cases=cases, agree=agree, bench=rows), f, indent=1)
    sys.exit(0 if total == agree else 1)


if __name__ == "__main__":
    main()
