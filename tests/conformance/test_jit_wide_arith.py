#!/usr/bin/env python3
"""Differential tests of the native wide-arithmetic JITs (i64.add128, i64.sub128, i64.mul_wide_s,
i64.mul_wide_u; Wasm 0xFC 19..22) against the verified interpreter, a Python oracle, and other engines.

Every call goes through `jit_test --batch --require-native` (out/jit_test on ARM64,
out/jit_test_x86_64 on x86_64), which runs it on fresh instances of the interpreter and the JIT and
compares the trap code, every result, linear memory and the globals bit for bit; the results must
also equal the Python oracle. Modules are assembled here, so the suite needs no WebAssembly tools.

  edges     every opcode on all ordered pairs (mul) or a carry/borrow-chain set of 4-tuples
            (add/sub) of 0, 1, -1, INT64_MIN, INT64_MAX, 2^32 +- 1, ..., with each operand a
            parameter, an imm8 / imm32 / 64-bit constant, a computed value, a global or a load, at
            operand-stack depths 0..9, results returned, fused into `local.set hi ; local.set lo`
            (also onto the operands' own locals, swapped, or the same local twice), teed or stored
  fuzz      random well-typed programs mixing the four opcodes with i64 arithmetic, memory,
            globals, select, if / loop / br_if (with branch hints), calls with two results, and
            simd128 (which sends the function to the SIMD compiler)
  kernels   GF(2^255-19) multiplication in radix 2^51, a 256 x 256 -> 512-bit product, 256-bit
            add / sub with carry and borrow chains, a signed 128-bit dot product; each also
            checked against a Python big-integer model
  engines   (--engines) one `drive(seed, n)` export per fuzz module calls every function n times
            on pseudo-random arguments and hashes the results, memory and globals: the hash must
            agree between this JIT, the interpreter, the Python model, Wasmtime (the same module,
            `-W wide-arithmetic=y`) and V8 (a twin in which every wide opcode is a call to a plain
            i64 implementation, since V8 has no wide-arithmetic)

  python3 tests/conformance/test_jit_wide_arith.py [--jit-test PATH] [--fuzz N] [--seed S]
          [--engines N [--engine-reps R]] [--wasmtime PATH] [--node PATH] [--bench] [--json OUT]

Exit status 0 iff there are 0 disagreements and every function ran native code.
"""
import argparse
import json
import os
import platform
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
M32 = (1 << 32) - 1
M64 = (1 << 64) - 1
M128 = (1 << 128) - 1
EDGES = [0, 1, 2, M64, M64 - 1, 1 << 63, (1 << 63) - 1, (1 << 63) + 1, M32, 1 << 32, (1 << 32) + 1,
         0x7FFF_FFFF, 0x8000_0000, 0xFFFF_FFFF_0000_0000, 0x5555_5555_5555_5555, 0xAAAA_AAAA_AAAA_AAAA]


def s64(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


# ---- oracle -----------------------------------------------------------------------------------

def add128(alo, ahi, blo, bhi):
    r = ((ahi << 64 | alo) + (bhi << 64 | blo)) & M128
    return r & M64, r >> 64


def sub128(alo, ahi, blo, bhi):
    r = ((ahi << 64 | alo) - (bhi << 64 | blo)) & M128
    return r & M64, r >> 64


def mul_wide_u(a, b):
    r = a * b
    return r & M64, r >> 64


def mul_wide_s(a, b):
    r = (s64(a) * s64(b)) & M128
    return r & M64, r >> 64


WIDE = {"i64.add128": (4, add128, 0x13), "i64.sub128": (4, sub128, 0x14),
        "i64.mul_wide_s": (2, mul_wide_s, 0x15), "i64.mul_wide_u": (2, mul_wide_u, 0x16)}


def rotl(x, n):
    n &= 63
    return ((x << n) | (x >> (64 - n))) & M64


BIN = {
    "i64.add": lambda a, b: (a + b) & M64,
    "i64.sub": lambda a, b: (a - b) & M64,
    "i64.mul": lambda a, b: (a * b) & M64,
    "i64.and": lambda a, b: a & b,
    "i64.or": lambda a, b: a | b,
    "i64.xor": lambda a, b: a ^ b,
    "i64.shl": lambda a, b: (a << (b & 63)) & M64,
    "i64.shr_u": lambda a, b: a >> (b & 63),
    "i64.shr_s": lambda a, b: (s64(a) >> (b & 63)) & M64,
    "i64.rotl": lambda a, b: rotl(a, b),
    "i64.rotr": lambda a, b: rotl(a, 64 - (b & 63)),
}
CMP = {
    "i64.lt_u": lambda a, b: a < b,
    "i64.gt_u": lambda a, b: a > b,
    "i64.lt_s": lambda a, b: s64(a) < s64(b),
    "i64.ge_s": lambda a, b: s64(a) >= s64(b),
    "i64.eq": lambda a, b: a == b,
    "i64.ne": lambda a, b: a != b,
}


# ---- assembler --------------------------------------------------------------------------------

def uleb(n):
    if n < 0:
        raise ValueError(f"uleb of {n}")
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


TYPES = {"i32": 0x7F, "i64": 0x7E, "v128": 0x7B}
OPC = {"unreachable": 0x00, "nop": 0x01, "else": 0x05, "end": 0x0B, "return": 0x0F, "drop": 0x1A, "select": 0x1B,
       "i32.eqz": 0x45, "i64.eqz": 0x50, "i64.eq": 0x51, "i64.ne": 0x52, "i64.lt_s": 0x53, "i64.lt_u": 0x54,
       "i64.gt_s": 0x55, "i64.gt_u": 0x56, "i64.le_s": 0x57, "i64.le_u": 0x58, "i64.ge_s": 0x59, "i64.ge_u": 0x5A,
       "i32.add": 0x6A, "i32.sub": 0x6B, "i32.and": 0x71, "i32.or": 0x72, "i32.ne": 0x47,
       "i64.add": 0x7C, "i64.sub": 0x7D, "i64.mul": 0x7E, "i64.and": 0x83, "i64.or": 0x84, "i64.xor": 0x85,
       "i64.shl": 0x86, "i64.shr_s": 0x87, "i64.shr_u": 0x88, "i64.rotl": 0x89, "i64.rotr": 0x8A,
       "i32.wrap_i64": 0xA7, "i64.extend_i32_u": 0xAD}
MEMOPS = {"i64.load": 0x29, "i64.store": 0x37}


class Module:
    """Functions are (name, params, results, locals, code); code is a token string, immediates follow
    their mnemonic: `local.get 3`, `i64.const -1`, `i64.load 16` (offset), `block T` / `loop T` /
    `if T` (T is `-` or a value type), `call 2`, `br_if 0`. `hint0` / `hint1` before an `if` or
    `br_if` records a branch hint (0 unlikely, 1 likely) for the metadata.code.branch_hint section."""

    def __init__(self):
        self.types, self.funcs, self.globals, self.data = [], [], [], []

    def type(self, params, results):
        t = (tuple(params), tuple(results))
        if t not in self.types:
            self.types.append(t)
        return self.types.index(t)

    def func(self, name, params, results, locals_, code):
        self.funcs.append((name, self.type(params, results), list(locals_), code))
        return len(self.funcs) - 1

    def asm(self, code, hints=None, base=0):
        out = bytearray()
        tok = iter(code.split())
        num = lambda: int(next(tok), 0)  # noqa: E731
        pending = None
        for t in tok:
            if t in ("hint0", "hint1"):
                pending = int(t[-1])
                continue
            if t in ("if", "br_if") and pending is not None and hints is not None:
                hints.append((base + len(out), pending))
            pending = None
            if t in OPC:
                out.append(OPC[t])
            elif t in WIDE:
                out += bytes([0xFC, WIDE[t][2]])
            elif t in ("local.get", "local.set", "local.tee", "global.get", "global.set"):
                out.append({"local.get": 0x20, "local.set": 0x21, "local.tee": 0x22, "global.get": 0x23, "global.set": 0x24}[t])
                out += uleb(num())
            elif t in ("i32.const", "i64.const"):
                w = int(t[1:3])
                out.append(0x41 if w == 32 else 0x42)
                out += sleb(num(), w)
            elif t in ("block", "loop", "if"):
                out.append({"block": 2, "loop": 3, "if": 4}[t])
                b = next(tok)
                out += b"\x40" if b == "-" else bytes([TYPES[b]])
            elif t in ("br", "br_if", "call"):
                out.append({"br": 0x0C, "br_if": 0x0D, "call": 0x10}[t])
                out += uleb(num())
            elif t in MEMOPS:
                out.append(MEMOPS[t])
                out += b"\x03" + uleb(num())
            elif t == "i64x2.splat":
                out += b"\xfd\x12"
            elif t == "i64x2.extract_lane":
                out += b"\xfd\x1d" + bytes([num()])
            elif t == "i64x2.add":
                out += b"\xfd" + uleb(206)
            else:
                raise ValueError(f"unknown mnemonic {t}")
        return bytes(out)

    def encode(self, hints=True):
        tys = lambda ts: vec(bytes([TYPES[t]]) for t in ts)  # noqa: E731
        bodies, fh = [], []
        for idx, (_, _, locs, code) in enumerate(self.funcs):
            ldecl = vec(b"\x01" + bytes([TYPES[t]]) for t in locs)
            h = []
            body = ldecl + self.asm(code, h, len(ldecl)) + b"\x0b"
            if h:
                fh.append((idx, h))
            bodies.append(uleb(len(body)) + body)
        out = b"\0asm\1\0\0\0"

        def sec(i, b):
            nonlocal out
            out += bytes([i]) + uleb(len(b)) + b
        sec(1, vec(b"\x60" + tys(p) + tys(r) for p, r in self.types))
        sec(3, vec(uleb(f[1]) for f in self.funcs))
        sec(5, b"\x01\x01\x01\x02")
        if self.globals:
            sec(6, vec(b"\x7e\x01\x42" + sleb(v, 64) + b"\x0b" for v in self.globals))
        sec(7, vec(vec([bytes([b]) for b in f[0].encode()]) + b"\0" + uleb(i) for i, f in enumerate(self.funcs) if f[0]))
        if hints and fh:
            name = b"metadata.code.branch_hint"
            payload = vec([name[i:i + 1] for i in range(len(name))]) + vec(
                uleb(i) + vec(uleb(off) + b"\x01" + bytes([v]) for off, v in h) for i, h in fh)
            sec(0, payload)
        sec(10, vec(bodies))
        if self.data:
            sec(11, vec(b"\0\x41" + sleb(at, 32) + b"\x0b" + uleb(len(d)) + d for at, d in self.data))
        return out


# Plain-i64 implementations of the four opcodes, for engines without wide-arithmetic (V8).
EMUL = {
    "i64.add128": (["i64"] * 4, [], "local.get 0 local.get 2 i64.add local.get 0 local.get 2 i64.add local.get 0 "
                   "i64.lt_u i64.extend_i32_u local.get 1 i64.add local.get 3 i64.add"),
    "i64.sub128": (["i64"] * 4, [], "local.get 0 local.get 2 i64.sub local.get 1 local.get 3 i64.sub local.get 0 "
                   "local.get 2 i64.lt_u i64.extend_i32_u i64.sub"),
    # 32-bit limbs: locals 2..5 = a*b partial products p00 p01 p10 p11, 6 = middle column.
    "i64.mul_wide_u": (["i64"] * 2, ["i64"] * 5,
                       "local.get 0 i64.const 4294967295 i64.and local.tee 6 local.get 1 i64.const 4294967295 i64.and "
                       "i64.mul local.set 2 local.get 6 local.get 1 i64.const 32 i64.shr_u i64.mul local.set 3 "
                       "local.get 0 i64.const 32 i64.shr_u local.tee 6 local.get 1 i64.const 4294967295 i64.and "
                       "i64.mul local.set 4 local.get 6 local.get 1 i64.const 32 i64.shr_u i64.mul local.set 5 "
                       "local.get 2 i64.const 32 i64.shr_u local.get 3 i64.const 4294967295 i64.and i64.add "
                       "local.get 4 i64.const 4294967295 i64.and i64.add local.set 6 "
                       "local.get 2 i64.const 4294967295 i64.and local.get 6 i64.const 32 i64.shl i64.or "
                       "local.get 5 local.get 3 i64.const 32 i64.shr_u i64.add local.get 4 i64.const 32 i64.shr_u "
                       "i64.add local.get 6 i64.const 32 i64.shr_u i64.add"),
}


def emul_module_funcs(m):
    """Add the plain-i64 helpers to m; returns {opcode: function index}."""
    idx = {}
    for name, (params, locs, code) in EMUL.items():
        idx[name] = m.func("", params, ["i64", "i64"], locs, code)
    u = idx["i64.mul_wide_u"]
    # signed high half = unsigned high half - (a < 0 ? b : 0) - (b < 0 ? a : 0)
    idx["i64.mul_wide_s"] = m.func("", ["i64", "i64"], ["i64", "i64"], ["i64"],
                                   f"local.get 0 local.get 1 call {u} local.set 2 local.get 2 local.get 0 i64.const 63 "
                                   "i64.shr_s local.get 1 i64.and i64.sub local.get 1 i64.const 63 i64.shr_s local.get 0 "
                                   "i64.and i64.sub")
    return idx


def lower_wide(code, idx):
    return " ".join(f"call {idx[t]}" if t in idx else t for t in code.split())


# ---- running ----------------------------------------------------------------------------------

class Tally:
    def __init__(self):
        self.suites, self.failures = {}, []

    def add(self, suite, ok, detail=""):
        s = self.suites.setdefault(suite, {"calls": 0, "agree": 0})
        s["calls"] += 1
        if ok:
            s["agree"] += 1
        elif len(self.failures) < 40:
            self.failures.append(f"[{suite}] {detail}")


class Runner:
    def __init__(self, jit_test, td, keep_failures=True):
        self.jit_test, self.td, self.n, self.keep = jit_test, td, 0, keep_failures

    def run(self, tally, suite, module, calls):
        """calls: [(export, [u64 args], expected results or None)]"""
        self.n += 1
        path = os.path.join(self.td, f"{suite}_{self.n}.wasm")
        with open(path, "wb") as f:
            f.write(module.encode())
        text = "".join(" ".join([e, *map(str, a)]) + "\n" for e, a, _ in calls)
        r = subprocess.run([self.jit_test, "--require-native", "--batch", path], input=text, capture_output=True, text=True)
        lines = [l for l in r.stdout.splitlines() if not l.startswith("batch ")]
        bad = 0
        for i, (e, a, want) in enumerate(calls):
            line = lines[i] if i < len(lines) else f"<no output: exit {r.returncode} {r.stderr[-300:]}>"
            kv = dict(t.split("=", 1) for t in line.split()[1:] if "=" in t)
            got = [int(x) for x in kv.get("res", "").split(",") if x]
            ok = kv.get("match") == "1" and kv.get("native") == "1" and kv.get("status") == "0"
            if want is not None and got != [w & M64 for w in want]:
                ok = False
                line += f" expected={want}"
            bad += not ok
            tally.add(suite, ok, f"{path}: {e} {a}: {line}")
        if bad == 0 or not self.keep:
            os.unlink(path)
        return bad


# ---- 1. edges -----------------------------------------------------------------------------------

class Env:
    def __init__(self, nlocals, args, globals_, mem):
        self.l = list(args) + [0] * (nlocals - len(args))
        self.g = list(globals_)
        self.mem = bytearray(mem)

    def load(self, at):
        return struct.unpack_from("<Q", self.mem, at)[0]

    def store(self, at, v):
        struct.pack_into("<Q", self.mem, at, v & M64)


def mem_image(rng):
    return bytes(rng.randrange(256) for _ in range(512))


def operand(rng, kind, value, m_globals, slot, nparams, mem):
    """Code pushing one i64 operand and its value. kind: param, imm8, imm32, imm64, zero, expr,
    global, load. `slot` is the parameter for kind param."""
    if kind == "param":
        return f"local.get {slot}", None
    if kind in ("imm8", "imm32", "imm64", "zero"):
        return f"i64.const {s64(value)}", value
    if kind == "expr":  # a computed value: (param ^ c) + c2
        c, c2 = rng.choice(EDGES), rng.randrange(1 << 64)
        return f"local.get {slot} i64.const {s64(c)} i64.xor i64.const {s64(c2)} i64.add", ("expr", slot, c, c2)
    if kind == "global":
        m_globals.append(value)
        return f"global.get {len(m_globals) - 1}", value  # m_globals is the module's own list
    if kind == "load":
        at = rng.randrange(0, 504)
        return f"i32.const {at} i64.load 0", ("load", at)
    raise ValueError(kind)


def operand_value(spec, args, mem):
    if spec is None:
        return None
    if isinstance(spec, tuple) and spec[0] == "expr":
        _, slot, c, c2 = spec
        return ((args[slot] ^ c) + c2) & M64
    if isinstance(spec, tuple) and spec[0] == "load":
        return struct.unpack_from("<Q", mem, spec[1])[0]
    return spec


def const_for(kind, rng):
    if kind == "zero":
        return 0
    if kind == "imm8":
        return rng.randrange(-128, 128) & M64
    if kind == "imm32":
        return rng.choice([0x7FFF_FFFF, -0x8000_0000, 1000, -1000, 0x1234_5678]) & M64
    return rng.choice([M32, 1 << 32, (1 << 63) - 1, 1 << 63, 0x0123_4567_89AB_CDEF, rng.randrange(1 << 64)])


SINKS = ["return", "fuse", "fuse_swap", "fuse_onto_operands", "fuse_same", "tee", "store", "lo_hi_ops"]


def edge_function(rng, op, depth, kinds, sink, mem, glob):
    """One function: `depth` pending values below the operands, the given operand kinds, results
    consumed by `sink`. Returns (module function tuple pieces, evaluator(args) -> results, nparams)."""
    n, fn, _ = WIDE[op]
    nparams = n
    specs, codes = [], []
    for k in range(n):
        kind = kinds[k]
        val = const_for(kind, rng) if kind in ("imm8", "imm32", "imm64", "zero") else rng.choice(EDGES)
        code, spec = operand(rng, kind, val, glob, k, nparams, mem)
        if kind == "param":
            spec = ("param", k)
        codes.append(code)
        specs.append(spec)
    # Pending values below: params mixed with constants (some lazy, some computed into registers).
    pads, padv = [], []
    for d in range(depth):
        c = rng.randrange(1 << 64)
        if d % 3 == 0:
            pads.append(f"local.get {d % nparams}")
            padv.append(("param", d % nparams))
        elif d % 3 == 1:
            pads.append(f"local.get {d % nparams} i64.const {s64(c)} i64.mul")
            padv.append(("mul", d % nparams, c))
        else:
            pads.append(f"i64.const {s64(c)}")
            padv.append(("const", c))
    L0, L1 = nparams, nparams + 1          # two extra locals
    locs = ["i64", "i64"]
    body = " ".join(pads + codes + [op])
    # After the op: stack = pads..., lo, hi.
    if sink == "return":
        tail = "local.set %d" % L1 + " i64.xor" * depth + f" local.get {L1}" if depth else ""
    elif sink == "fuse":
        tail = f"local.set {L1} local.set {L0}" + " i64.xor" * (depth - 1) + (f" local.get {L0} i64.xor" if depth else f" local.get {L0}") + f" local.get {L1}"
    elif sink == "fuse_swap":
        tail = f"local.set {L0} local.set {L1}" + " i64.xor" * (depth - 1) + (f" local.get {L1} i64.xor" if depth else f" local.get {L1}") + f" local.get {L0}"
    elif sink == "fuse_onto_operands":
        # hi into the first operand's parameter, lo into the last one's (aliasing the inputs).
        tail = f"local.set 0 local.set {n - 1}" + " i64.xor" * (depth - 1) + (f" local.get {n - 1} i64.xor" if depth else f" local.get {n - 1}") + " local.get 0"
    elif sink == "fuse_same":
        tail = f"local.set {L0} local.set {L0}" + " i64.xor" * (depth - 1) + (f" local.get {L0} i64.xor" if depth else f" local.get {L0}") + f" local.get {L0}"
    elif sink == "tee":
        tail = f"local.tee {L1} i64.xor" + " i64.xor" * depth + f" local.get {L1}"
    elif sink == "store":
        tail = f"local.set {L1} local.set {L0}" + " i64.xor" * (depth - 1) + (" i64.const 0" if not depth else "") + \
               f" local.set {L1 + 1} i32.const 8 local.get {L0} i64.store 0 i32.const 16 local.get {L1} i64.store 0 " \
               f"local.get {L1 + 1} i32.const 8 i64.load 0 i32.const 16 i64.load 0"
        locs.append("i64")
    elif sink == "lo_hi_ops":
        tail = f"i64.sub" + " i64.xor" * depth + f" local.get 0"
    else:
        raise ValueError(sink)
    if sink == "return" and depth == 0:
        tail = ""
    code = body + " " + tail

    def ev(args):
        vals = [operand_value(s if not (isinstance(s, tuple) and s[0] == "param") else args[s[1]], args, mem) for s in specs]
        lo, hi = fn(*vals)
        pv = []
        for p in padv:
            if p[0] == "param":
                pv.append(args[p[1]])
            elif p[0] == "mul":
                pv.append((args[p[1]] * p[2]) & M64)
            else:
                pv.append(p[1])
        fold = 0
        for x in pv:
            fold ^= x
        if sink == "return":
            return [lo ^ fold, hi] if depth else [lo, hi]
        if sink == "fuse":
            return [fold ^ lo, hi]
        if sink == "fuse_swap":
            return [fold ^ lo, hi]
        if sink == "fuse_onto_operands":
            return [fold ^ lo, hi]
        if sink == "fuse_same":
            return [fold ^ lo, lo]
        if sink == "tee":
            return [lo ^ hi ^ fold, hi]
        if sink == "store":
            return [fold, lo, hi]
        if sink == "lo_hi_ops":
            return [((lo - hi) & M64) ^ fold, args[0]]
        raise ValueError(sink)
    nres = 3 if sink == "store" else 2
    return dict(params=["i64"] * nparams, results=["i64"] * nres, locals=locs, code=code, ev=ev)


def suite_edges(run, tally, rng, scale):
    kinds_all = ["param", "imm8", "imm32", "imm64", "zero", "expr", "global", "load"]
    pairs = [(a, b) for a in EDGES for b in EDGES]
    for op, (n, _, _) in WIDE.items():
        # Exhaustive edge pairs (mul) / carry-borrow chains (add, sub) on parameters, stack depth 0.
        m = Module()
        mem = mem_image(rng)
        m.data.append((0, mem))
        f = edge_function(rng, op, 0, ["param"] * n, "return", mem, m.globals)
        m.func("f", f["params"], f["results"], f["locals"], f["code"])
        if n == 2:
            argsets = pairs
        else:
            chain = [0, 1, M64, M64 - 1, 1 << 63, (1 << 63) - 1, M32, 1 << 32]
            argsets = [(a, b, c, d) for a in chain for b in chain[:4] for c in chain for d in chain[:4]]
            argsets += [tuple(rng.choice(EDGES) for _ in range(4)) for _ in range(300)]
        calls = [("f", list(a), f["ev"](list(a))) for a in argsets]
        run.run(tally, "edges", m, calls)
        # Every operand kind in every position, every stack depth, every result sink.
        combos = []
        for depth in range(10):
            for sink in SINKS:
                for _ in range(max(1, scale)):
                    combos.append((depth, sink, [rng.choice(kinds_all) for _ in range(n)]))
        rng.shuffle(combos)
        for chunk in range(0, len(combos), 24):
            m = Module()
            mem = mem_image(rng)
            m.data.append((0, mem))
            calls = []
            for j, (depth, sink, kinds) in enumerate(combos[chunk:chunk + 24]):
                f = edge_function(rng, op, depth, kinds, sink, mem, m.globals)
                m.func(f"f{j}", f["params"], f["results"], f["locals"], f["code"])
                for _ in range(6):
                    args = [rng.choice(EDGES) if rng.random() < 0.6 else rng.randrange(1 << 64) for _ in range(n)]
                    calls.append((f"f{j}", args, f["ev"](args)))
            run.run(tally, "edges", m, calls)


# ---- 2. fuzz ------------------------------------------------------------------------------------

class Gen:
    """Random function bodies over i64 locals with a Python evaluator (statements mutate Env)."""

    def __init__(self, rng, nlocals, nglobals, helpers, simd):
        self.rng, self.nl, self.ng, self.helpers, self.simd = rng, nlocals, nglobals, helpers, simd
        self.tmp = nlocals - 1          # scratch local for the high half of a wide expression
        self.ctr = nlocals - 2          # loop counter local

    def const(self):
        r = self.rng
        return r.choice(EDGES + [r.randrange(-128, 128) & M64, r.randrange(1 << 64), r.randrange(1 << 31)])

    def local(self):
        return self.rng.randrange(self.nl - 2)

    def expr(self, d):
        r = self.rng
        k = r.randrange(12 if d < 3 else 3)
        if k == 0:
            x = self.local()
            return f"local.get {x}", lambda e: e.l[x]
        if k == 1:
            c = self.const()
            return f"i64.const {s64(c)}", lambda e: c
        if k == 2 and self.ng:
            g = r.randrange(self.ng)
            return f"global.get {g}", lambda e: e.g[g]
        if k in (3, 4):
            op = r.choice(list(BIN))
            (ca, fa), (cb, fb) = self.expr(d + 1), self.expr(d + 1)
            f = BIN[op]
            return f"{ca} {cb} {op}", lambda e: f(fa(e), fb(e))
        if k == 5:
            ca, fa = self.expr(d + 1)
            off = r.choice([0, 8, 16, 100])
            return (f"{ca} i32.wrap_i64 i32.const 248 i32.and i64.load {off}",
                    lambda e: e.load((fa(e) & 248) + off))
        if k in (6, 7, 8):
            return self.wide_expr(d)
        if k == 9:
            # deep: several pending values under a wide expression
            pads = [self.expr(d + 2) for _ in range(r.randrange(2, 7))]
            cw, fw = self.wide_expr(d + 1)
            code = " ".join(c for c, _ in pads) + " " + cw + " i64.xor" * len(pads)

            def ev(e, pads=pads, fw=fw):
                vs = [f(e) for _, f in pads]
                acc = fw(e)
                for v in reversed(vs):
                    acc ^= v
                return acc
            return code, ev
        if k == 10:
            (ca, fa), (cb, fb) = self.expr(d + 1), self.expr(d + 1)
            cc, fc = self.cond(d + 1)
            return f"{ca} {cb} {cc} select", lambda e: (lambda a, b, c: a if c else b)(fa(e), fb(e), fc(e))
        if k == 11 and self.simd:
            ca, fa = self.expr(d + 1)
            cb, fb = self.expr(d + 1)
            return (f"{ca} i64x2.splat {cb} i64x2.splat i64x2.add i64x2.extract_lane 1",
                    lambda e: (fa(e) + fb(e)) & M64)
        if d >= 3:
            x = self.local()
            return f"local.get {x}", lambda e: e.l[x]
        return self.wide_expr(d)

    def wide_args(self, d, n):
        return [self.expr(d + 1) for _ in range(n)]

    def wide_expr(self, d):
        r = self.rng
        op = r.choice(list(WIDE))
        n, fn, _ = WIDE[op]
        args = self.wide_args(d, n)
        code = " ".join(c for c, _ in args) + " " + op
        how = r.randrange(5)
        t = self.tmp

        def run(e):
            return fn(*[f(e) for _, f in args])
        if how == 0:
            return code + " drop", lambda e: run(e)[0]
        if how == 1:
            def ev(e):
                lo, hi = run(e)
                e.l[t] = hi
                return hi
            return code + f" local.set {t} drop local.get {t}", ev
        if how == 2:
            return code + " i64.xor", lambda e: (lambda p: p[0] ^ p[1])(run(e))
        if how == 3:
            return code + " i64.add", lambda e: (lambda p: (p[0] + p[1]) & M64)(run(e))
        return code + " i64.sub", lambda e: (lambda p: (p[0] - p[1]) & M64)(run(e))

    def cond(self, d):
        r = self.rng
        if r.random() < 0.3:
            ca, fa = self.expr(d + 1)
            return f"{ca} i64.eqz", lambda e: fa(e) == 0
        op = r.choice(list(CMP))
        (ca, fa), (cb, fb) = self.expr(d + 1), self.expr(d + 1)
        f = CMP[op]
        return f"{ca} {cb} {op}", lambda e: f(fa(e), fb(e))

    def hint(self):
        return self.rng.choice(["", "hint0 ", "hint1 "])

    def stmt(self, d):
        r = self.rng
        k = r.randrange(9 if d < 2 else 6)
        if k <= 1:
            x = self.local()
            ca, fa = self.expr(0)

            def ev(e):
                e.l[x] = fa(e)
            return f"{ca} local.set {x}", ev
        if k in (2, 3):
            # wide op whose two results are consumed by local.set hi ; local.set lo
            op = r.choice(list(WIDE))
            n, fn, _ = WIDE[op]
            args = self.wide_args(0, n)
            hi, lo = self.local(), self.local()
            if r.random() < 0.3:  # onto the operands' own locals
                srcs = [int(c.split()[1]) for c, _ in args if c.startswith("local.get") and len(c.split()) == 2]
                if srcs:
                    hi = r.choice(srcs)
                    lo = r.choice(srcs)

            def ev(e):
                l, h = fn(*[f(e) for _, f in args])
                e.l[hi] = h
                e.l[lo] = l
            return " ".join(c for c, _ in args) + f" {op} local.set {hi} local.set {lo}", ev
        if k == 4 and self.ng:
            g = r.randrange(self.ng)
            ca, fa = self.expr(0)

            def ev(e):
                e.g[g] = fa(e)
            return f"{ca} global.set {g}", ev
        if k == 5:
            at = r.randrange(0, 248, 8)
            ca, fa = self.expr(0)

            def ev(e):
                e.store(at, fa(e))
            return f"i32.const {at} {ca} i64.store 0", ev
        if k in (6, 7):
            cc, fc = self.cond(0)
            a = [self.stmt(d + 1) for _ in range(r.randrange(1, 3))]
            b = [self.stmt(d + 1) for _ in range(r.randrange(0, 3))]

            def ev(e):
                for _, f in (a if fc(e) else b):
                    f(e)
            code = f"{cc} {self.hint()}if - " + " ".join(c for c, _ in a)
            if b:
                code += " else " + " ".join(c for c, _ in b)
            return code + " end", ev
        if k == 7 and d == 0:
            trips = r.randrange(1, 5)
            body = [self.stmt(d + 1) for _ in range(r.randrange(1, 3))]
            c = self.ctr

            def ev(e):
                e.l[c] = trips
                while True:
                    for _, f in body:
                        f(e)
                    e.l[c] = (e.l[c] - 1) & M64
                    if e.l[c] == 0:
                        break
            code = (f"i64.const {trips} local.set {c} loop - " + " ".join(x for x, _ in body) +
                    f" local.get {c} i64.const 1 i64.sub local.tee {c} i64.eqz i32.eqz {self.hint()}br_if 0 end")
            return code, ev
        if k == 8 and self.helpers:
            hidx, hfn = r.choice(self.helpers)
            args = [self.expr(1) for _ in range(4)]
            hi, lo = self.local(), self.local()

            def ev(e):
                l, h = hfn([f(e) for _, f in args])
                e.l[hi] = h
                e.l[lo] = l
            return " ".join(c for c, _ in args) + f" call {hidx} local.set {hi} local.set {lo}", ev
        # block with an early exit
        cc, fc = self.cond(0)
        a = self.stmt(d + 1)
        b = self.stmt(d + 1)

        def ev(e):
            a[1](e)
            if not fc(e):
                b[1](e)
        return f"block - {a[0]} {cc} {self.hint()}br_if 0 {b[0]} end", ev


def helper_function(rng):
    """A callee with two results: one wide op of each kind on its four parameters."""
    ops = list(WIDE)
    rng.shuffle(ops)
    o1, o2 = ops[0], ops[1]
    n1, f1, _ = WIDE[o1]
    n2, f2, _ = WIDE[o2]
    a1 = " ".join(f"local.get {k}" for k in range(n1))
    a2 = " ".join(f"local.get {3 - k}" for k in range(n2))
    code = f"{a1} {o1} local.set 5 local.set 4 {a2} {o2} local.get 5 i64.xor local.set 5 local.get 4 i64.add local.get 5"

    def ev(args):
        lo1, hi1 = f1(*args[:n1])
        lo2, hi2 = f2(*[args[3 - k] for k in range(n2)])
        return [(lo2 + lo1) & M64, hi2 ^ hi1]
    return code, ev


def fuzz_module(rng, nfuncs=5):
    """A module of random functions (params i64 x4, results i64 x2) and two helpers."""
    m = Module()
    mem = mem_image(rng)
    m.data.append((0, mem))
    nglobals = rng.randrange(0, 4)
    m.globals = [rng.choice(EDGES) for _ in range(nglobals)]
    helpers = []
    for _ in range(2):
        code, ev = helper_function(rng)
        idx = m.func("", ["i64"] * 4, ["i64", "i64"], ["i64", "i64"], code)
        helpers.append((idx, ev))
    funcs = []
    for j in range(nfuncs):
        nl = 4 + rng.randrange(3, 8)
        g = Gen(rng, nl, nglobals, helpers, simd=rng.random() < 0.25)
        stmts = [g.stmt(0) for _ in range(rng.randrange(3, 9))]
        r1, f1 = g.expr(1)
        code = " ".join(c for c, _ in stmts) + f" {r1} local.get {g.local()} "
        last = int(code.split()[-1])

        def ev(args, stmts=stmts, f1=f1, last=last, nl=nl):
            e = Env(nl, args, m.globals, mem)
            for _, f in stmts:
                f(e)
            return [f1(e), e.l[last]], e
        m.func(f"f{j}", ["i64"] * 4, ["i64", "i64"], ["i64"] * (nl - 4), code)
        funcs.append((f"f{j}", ev))
    return m, mem, funcs


def suite_fuzz(run, tally, rng, n):
    for _ in range(n):
        m, mem, funcs = fuzz_module(rng)
        calls = []
        for name, ev in funcs:
            for _ in range(8):
                args = [rng.choice(EDGES) if rng.random() < 0.5 else rng.randrange(1 << 64) for _ in range(4)]
                calls.append((name, args, ev(args)[0]))
        run.run(tally, "fuzz", m, calls)


# ---- 3. kernels ---------------------------------------------------------------------------------

P25519 = (1 << 255) - 19
MASK51 = (1 << 51) - 1


def fe51_mul_model(a, b):
    """libsodium fe25519_mul (ref10 radix 2^51, 128-bit accumulators), exactly."""
    a0, a1, a2, a3, a4 = a
    b0, b1, b2, b3, b4 = b
    b1_19, b2_19, b3_19, b4_19 = b1 * 19, b2 * 19, b3 * 19, b4 * 19
    r0 = a0 * b0 + a1 * b4_19 + a2 * b3_19 + a3 * b2_19 + a4 * b1_19
    r1 = a0 * b1 + a1 * b0 + a2 * b4_19 + a3 * b3_19 + a4 * b2_19
    r2 = a0 * b2 + a1 * b1 + a2 * b0 + a3 * b4_19 + a4 * b3_19
    r3 = a0 * b3 + a1 * b2 + a2 * b1 + a3 * b0 + a4 * b4_19
    r4 = a0 * b4 + a1 * b3 + a2 * b2 + a3 * b1 + a4 * b0
    r = [x & M128 for x in (r0, r1, r2, r3, r4)]
    out = [0] * 5
    carry = r[0] >> 51
    out[0] = r[0] & MASK51
    r[1] = (r[1] + carry) & M128
    carry = r[1] >> 51
    out[1] = r[1] & MASK51
    r[2] = (r[2] + carry) & M128
    carry = r[2] >> 51
    out[2] = r[2] & MASK51
    r[3] = (r[3] + carry) & M128
    carry = r[3] >> 51
    out[3] = r[3] & MASK51
    r[4] = (r[4] + carry) & M128
    carry = r[4] >> 51
    out[4] = r[4] & MASK51
    out[0] = (out[0] + (carry & M64) * 19) & M64
    out[1] = (out[1] + (out[0] >> 51)) & M64
    out[0] &= MASK51
    return out


def fe51_mul_wasm():
    """fe25519_mul(out, a, b) on 5 x u64 limbs at the given addresses (locals 0..2), written the way
    clang lowers libsodium's __int128 code with wide-arithmetic: mul_wide_u + add128 chains."""
    # locals: 3..7 = a0..a4, 8..12 = b0..b4, 13..16 = b1_19..b4_19, 17/18 = acc lo/hi, 19 carry, 20..24 r lo/hi tmp
    code = []
    for k in range(5):
        code.append(f"local.get 1 i64.load {8 * k} local.set {3 + k}")
        code.append(f"local.get 2 i64.load {8 * k} local.set {8 + k}")
    for k in range(1, 5):
        code.append(f"local.get {8 + k} i64.const 19 i64.mul local.set {12 + k}")
    a = lambda k: 3 + k  # noqa: E731
    b = lambda k: 8 + k  # noqa: E731
    b19 = lambda k: 12 + k  # noqa: E731
    terms = [
        [(0, b(0)), (1, b19(4)), (2, b19(3)), (3, b19(2)), (4, b19(1))],
        [(0, b(1)), (1, b(0)), (2, b19(4)), (3, b19(3)), (4, b19(2))],
        [(0, b(2)), (1, b(1)), (2, b(0)), (3, b19(4)), (4, b19(3))],
        [(0, b(3)), (1, b(2)), (2, b(1)), (3, b(0)), (4, b19(4))],
        [(0, b(4)), (1, b(3)), (2, b(2)), (3, b(1)), (4, b(0))],
    ]
    # r_k lo/hi in locals 25+2k / 26+2k
    for k, ts in enumerate(terms):
        (x0, y0), rest = ts[0], ts[1:]
        code.append(f"local.get {a(x0)} local.get {y0} i64.mul_wide_u")
        for x, y in rest:
            code.append(f"local.get {a(x)} local.get {y} i64.mul_wide_u i64.add128")
        code.append(f"local.set {26 + 2 * k} local.set {25 + 2 * k}")
    # carry chain: out_k = r_k & mask; r_{k+1} += r_k >> 51 (128-bit shift of lo/hi)
    for k in range(4):
        lo, hi = 25 + 2 * k, 26 + 2 * k
        code.append(f"local.get 0 local.get {lo} i64.const {MASK51} i64.and i64.store {8 * k}")
        code.append(f"local.get {lo + 2} local.get {hi + 2} local.get {lo} i64.const 51 i64.shr_u local.get {hi} "
                    f"i64.const 13 i64.shl i64.or local.get {hi} i64.const 51 i64.shr_u i64.add128 "
                    f"local.set {hi + 2} local.set {lo + 2}")
    lo, hi = 33, 34
    code.append(f"local.get {lo} i64.const {MASK51} i64.and local.set 20")
    code.append(f"local.get {lo} i64.const 51 i64.shr_u local.get {hi} i64.const 13 i64.shl i64.or local.set 19")
    # out0 += carry * 19 ; out1 += out0 >> 51 ; out0 &= mask
    code.append(f"local.get 0 i64.load 0 local.get 19 i64.const 19 i64.mul i64.add local.set 21")
    code.append(f"local.get 0 local.get 0 i64.load 8 local.get 21 i64.const 51 i64.shr_u i64.add i64.store 8")
    code.append(f"local.get 0 local.get 21 i64.const {MASK51} i64.and i64.store 0")
    code.append(f"local.get 0 local.get 20 i64.store 32")
    return " ".join(code), ["i64"] * 32


def mul256_wasm():
    """out[8] = a[4] * b[4] (little-endian u64 limbs), schoolbook with mul_wide_u / add128."""
    # locals 3..6 a, 7..10 b, 11..18 out accum, 19/20 lo/hi, 21 carry
    code = []
    for k in range(4):
        code.append(f"local.get 1 i64.load {8 * k} local.set {3 + k} local.get 2 i64.load {8 * k} local.set {7 + k}")
    for k in range(8):
        code.append(f"i64.const 0 local.set {11 + k}")
    for i in range(4):
        code.append("i64.const 0 local.set 21")
        for j in range(4):
            # (lo, hi) = a_i * b_j + out_{i+j} + carry ; out_{i+j} = lo ; carry = hi
            code.append(f"local.get {3 + i} local.get {7 + j} i64.mul_wide_u local.get {11 + i + j} i64.const 0 i64.add128 "
                        f"local.get 21 i64.const 0 i64.add128 local.set 21 local.set {11 + i + j}")
        code.append(f"local.get 21 local.set {11 + i + 4}")
    for k in range(8):
        code.append(f"local.get 0 local.get {11 + k} i64.store {8 * k}")
    return " ".join(code), ["i64"] * 19


def addsub256_wasm():
    """out = a + b and out2 = a - b mod 2^256, with add128 / sub128 carry and borrow chains."""
    # locals 3..10 a,b limbs; 11/12 lo/hi; 13 carry
    code = []
    for k in range(4):
        code.append(f"local.get 1 i64.load {8 * k} local.set {3 + k} local.get 2 i64.load {8 * k} local.set {7 + k}")
    # sum: low 128 = add128(a0,a1,b0,b1); carry = (sum_hi < a1) | (sum_hi == a1 & sum_lo < a0)
    code.append("local.get 3 local.get 4 local.get 7 local.get 8 i64.add128 local.set 12 local.set 11")
    code.append("local.get 0 local.get 11 i64.store 0 local.get 0 local.get 12 i64.store 8")
    code.append("local.get 12 local.get 4 i64.lt_u local.get 12 local.get 4 i64.eq local.get 11 local.get 3 i64.lt_u "
                "i32.and i32.or i64.extend_i32_u local.set 13")
    code.append("local.get 5 local.get 6 local.get 9 local.get 10 i64.add128 local.get 13 i64.const 0 i64.add128 "
                "local.set 12 local.set 11 local.get 0 local.get 11 i64.store 16 local.get 0 local.get 12 i64.store 24")
    # difference
    code.append("local.get 3 local.get 4 local.get 7 local.get 8 i64.sub128 local.set 12 local.set 11")
    code.append("local.get 0 local.get 11 i64.store 32 local.get 0 local.get 12 i64.store 40")
    code.append("local.get 4 local.get 8 i64.lt_u local.get 4 local.get 8 i64.eq local.get 3 local.get 7 i64.lt_u "
                "i32.and i32.or i64.extend_i32_u local.set 13")
    code.append("local.get 5 local.get 6 local.get 9 local.get 10 i64.sub128 local.get 13 i64.const 0 i64.sub128 "
                "local.set 12 local.set 11 local.get 0 local.get 11 i64.store 48 local.get 0 local.get 12 i64.store 56")
    return " ".join(code), ["i64"] * 11


def sdot_wasm():
    """(lo, hi) = sum over k < n of s64(a[k]) * s64(b[k]) as a signed 128-bit accumulator."""
    # params: a ptr, b ptr, n ; locals 3/4 acc, 5 k
    code = ("i64.const 0 local.set 3 i64.const 0 local.set 4 i64.const 0 local.set 5 "
            "block - local.get 2 i64.eqz br_if 0 loop - "
            "local.get 3 local.get 4 "
            "local.get 0 local.get 5 i64.const 3 i64.shl i64.add i32.wrap_i64 i64.load 0 "
            "local.get 1 local.get 5 i64.const 3 i64.shl i64.add i32.wrap_i64 i64.load 0 "
            "i64.mul_wide_s i64.add128 local.set 4 local.set 3 "
            "local.get 5 i64.const 1 i64.add local.tee 5 local.get 2 i64.lt_u hint1 br_if 0 end end "
            "local.get 3 local.get 4")
    return code, ["i64"] * 3


def kernel_module():
    m = Module()
    code, locs = fe51_mul_wasm()
    m.func("fe_mul", ["i32"] * 3, [], locs, code)
    code, locs = mul256_wasm()
    m.func("mul256", ["i32"] * 3, [], locs, code)
    code, locs = addsub256_wasm()
    m.func("addsub256", ["i32"] * 3, [], locs, code)
    code, locs = sdot_wasm()
    m.func("sdot", ["i64"] * 3, ["i64", "i64"], locs, code)
    # Bench drivers: n repetitions of each kernel over the buffers at 0x1000.. (results chained).
    m.func("bench_fe_mul", ["i64"], ["i64"], [],
           "block - loop - i32.const 4096 i32.const 4096 i32.const 4136 call 0 local.get 0 i64.const 1 i64.sub "
           "local.tee 0 i64.eqz br_if 1 br 0 end end i32.const 4096 i64.load 0")
    m.func("bench_mul256", ["i64"], ["i64"], [],
           "block - loop - i32.const 8192 i32.const 8192 i32.const 8256 call 1 local.get 0 i64.const 1 i64.sub "
           "local.tee 0 i64.eqz br_if 1 br 0 end end i32.const 8192 i64.load 0")
    m.func("bench_sdot", ["i64"], ["i64"], ["i64"],
           "block - loop - i64.const 12288 i64.const 16384 i64.const 512 call 3 local.get 1 i64.xor i64.xor local.set 1 "
           "local.get 0 i64.const 1 i64.sub local.tee 0 i64.eqz br_if 1 br 0 end end local.get 1")
    return m


def suite_kernels(run, tally, rng, n):
    # fe_mul, mul256, addsub256: inputs written by a data segment per call is impossible (fresh
    # instances), so each call gets its own module with the inputs in memory; batched below.
    for _ in range(n):
        mk = kernel_module()
        a = [rng.randrange(1 << 54) for _ in range(5)]
        b = [rng.randrange(1 << 54) for _ in range(5)]
        x = [rng.choice(EDGES) if rng.random() < 0.3 else rng.randrange(1 << 64) for _ in range(4)]
        y = [rng.choice(EDGES) if rng.random() < 0.3 else rng.randrange(1 << 64) for _ in range(4)]
        sa = [rng.choice(EDGES) if rng.random() < 0.3 else rng.randrange(1 << 64) for _ in range(64)]
        sb = [rng.choice(EDGES) if rng.random() < 0.3 else rng.randrange(1 << 64) for _ in range(64)]
        mk.data += [(256, b"".join(struct.pack("<Q", v) for v in a + b)),
                    (512, b"".join(struct.pack("<Q", v) for v in x + y)),
                    (1024, b"".join(struct.pack("<Q", v) for v in sa)),
                    (2048, b"".join(struct.pack("<Q", v) for v in sb))]
        # fe_mul writes 5 limbs at 0; check them through a reader export.
        mk.func("fe_check", [], ["i64"] * 5, [],
                "i32.const 0 i32.const 256 i32.const 296 call 0 " + " ".join(f"i32.const {8 * k} i64.load 0" for k in range(5)))
        mk.func("mul_check", [], ["i64"] * 8, [],
                "i32.const 0 i32.const 512 i32.const 544 call 1 " + " ".join(f"i32.const {8 * k} i64.load 0" for k in range(8)))
        mk.func("as_check", [], ["i64"] * 8, [],
                "i32.const 0 i32.const 512 i32.const 544 call 2 " + " ".join(f"i32.const {8 * k} i64.load 0" for k in range(8)))
        fe = fe51_mul_model(a, b)
        prod = sum(v << (64 * k) for k, v in enumerate(x)) * sum(v << (64 * k) for k, v in enumerate(y))
        X = sum(v << (64 * k) for k, v in enumerate(x))
        Y = sum(v << (64 * k) for k, v in enumerate(y))
        s, dd = (X + Y) % (1 << 256), (X - Y) % (1 << 256)
        acc = sum(s64(p) * s64(q) for p, q in zip(sa, sb)) & M128
        ok_fe = (sum(v << (51 * k) for k, v in enumerate(fe)) - (sum(v << (51 * k) for k, v in enumerate(a)) *
                                                                 sum(v << (51 * k) for k, v in enumerate(b)))) % P25519 == 0
        tally.add("kernels", ok_fe, f"fe51 model is not a multiplication mod p for {a} {b}")
        calls = [("fe_check", [], fe),
                 ("mul_check", [], [(prod >> (64 * k)) & M64 for k in range(8)]),
                 ("as_check", [], [(s >> (64 * k)) & M64 for k in range(4)] + [(dd >> (64 * k)) & M64 for k in range(4)]),
                 ("sdot", [1024, 2048, 64], [acc & M64, acc >> 64])]
        run.run(tally, "kernels", mk, calls)


# ---- 4. other engines ---------------------------------------------------------------------------

def drive_code(funcs_idx, nlocals_scratch):
    """drive(seed, n) -> i64: xorshift64 arguments, every function called n times, hash of results.
    locals: 0 seed/state, 1 n, 2 h, 3..6 args, 7 i, 8 r1, 9 r2."""
    calls = []
    for fi in funcs_idx:
        gen = []
        for a in range(4):
            gen.append("local.get 0 local.get 0 i64.const 13 i64.shl i64.xor local.tee 0 local.get 0 i64.const 7 "
                       "i64.shr_u i64.xor local.tee 0 local.get 0 i64.const 17 i64.shl i64.xor local.tee 0 "
                       f"local.set {3 + a}")
        calls.append(" ".join(gen) + f" local.get 3 local.get 4 local.get 5 local.get 6 call {fi} local.set 9 local.set 8 "
                     "local.get 2 local.get 8 i64.xor i64.const 1099511628211 i64.mul local.get 9 i64.add i64.const 31 "
                     "i64.rotl local.set 2")
    return ("block - local.get 1 i64.eqz br_if 0 loop - " + " ".join(calls) +
            " local.get 1 i64.const 1 i64.sub local.tee 1 i64.eqz i32.eqz br_if 0 end end "
            "local.get 2 i32.const 0 i64.load 0 i64.xor i32.const 64 i64.load 0 i64.add")


def drive_model(funcs, mem, globals_, seed, n):
    st = seed & M64
    h = 0
    env_mem, env_g = bytearray(mem), list(globals_)
    for _ in range(n):
        for _, ev in funcs:
            args = []
            for _ in range(4):
                st ^= (st << 13) & M64
                st ^= st >> 7
                st ^= (st << 17) & M64
                args.append(st)
            # functions see the memory and globals left by the previous call
            res, e = ev_with_state(ev, args, env_mem, env_g)
            env_mem, env_g = e.mem, e.g
            h = (((h ^ res[0]) * 1099511628211 + res[1]) & M64)
            h = rotl(h, 31)
    return (h ^ struct.unpack_from("<Q", env_mem, 0)[0]) + struct.unpack_from("<Q", env_mem, 64)[0] & M64


def ev_with_state(ev, args, mem, g):
    # ev builds a fresh Env from the module's initial state; rebuild it with the live state instead.
    cell = {}
    orig_init = Env.__init__

    def init(self, nlocals, a, globals_, mem_):
        orig_init(self, nlocals, a, g, mem)
        cell["e"] = self
    Env.__init__ = init
    try:
        res, e = ev(args)
    finally:
        Env.__init__ = orig_init
    return res, e


def suite_engines(run, tally, rng, n, args, td):
    wt, node = args.wasmtime, args.node
    host = os.path.join(td, "drive.mjs")
    with open(host, "w") as f:
        f.write("import fs from 'fs';\n"
                "const [,, file, seed, n] = process.argv;\n"
                "const {instance} = await WebAssembly.instantiate(fs.readFileSync(file));\n"
                "console.log(BigInt.asUintN(64, instance.exports.drive(BigInt(seed), BigInt(n))).toString());\n")
    total = 0
    for k in range(n):
        m, mem, funcs = fuzz_module(rng)
        fidx = [i for i, f in enumerate(m.funcs) if f[0].startswith("f")]
        reps = args.engine_reps
        m.func("drive", ["i64", "i64"], ["i64"], ["i64"] * 8, drive_code(fidx, 8))
        seed = rng.randrange(1, 1 << 64)
        want = drive_model(funcs, mem, m.globals, seed, reps)
        # this JIT and the interpreter (jit_test compares them, and the result with the model)
        run.run(tally, "engines", m, [("drive", [seed, reps], [want])])
        total += reps * len(fidx)
        path = os.path.join(td, f"drive_{k}.wasm")
        with open(path, "wb") as f:
            f.write(m.encode())
        if wt:
            r = subprocess.run([wt, "run", "-W", "wide-arithmetic=y", "--invoke", "drive", path, str(s64(seed)), str(reps)],
                               capture_output=True, text=True)
            got = r.stdout.strip().split()[-1] if r.stdout.strip() else r.stderr[-200:]
            ok = r.returncode == 0 and int(got) & M64 == want
            tally.add("wasmtime", ok, f"{path}: wasmtime {got} want {want}")
        if node:
            twin = Module()
            twin.data, twin.globals = m.data, m.globals
            idx = emul_module_funcs(twin)
            shift = len(twin.funcs)
            for name, ti, locs, code in m.funcs:
                code = " ".join(str(int(t) + shift) if prev == "call" else t
                                for prev, t in zip(["", *code.split()], code.split()))
                twin.funcs.append((name, twin.type(*m.types[ti]), locs, lower_wide(code, idx)))
            tpath = os.path.join(td, f"drive_twin_{k}.wasm")
            with open(tpath, "wb") as f:
                f.write(twin.encode())
            r = subprocess.run([node, host, tpath, str(seed), str(reps)], capture_output=True, text=True)
            got = r.stdout.strip() or r.stderr[-300:]
            ok = r.returncode == 0 and got.isdigit() and int(got) == want
            tally.add("v8", ok, f"{tpath}: V8 {got} want {want}")
    return total


# ---- benchmark ----------------------------------------------------------------------------------

def bench(args, td):
    rng = random.Random(7)
    m = kernel_module()
    m.data += [(4096, b"".join(struct.pack("<Q", rng.randrange(1 << 51)) for _ in range(10))),
               (8192, b"".join(struct.pack("<Q", rng.randrange(1 << 64)) for _ in range(8))),
               (12288, b"".join(struct.pack("<Q", rng.randrange(1 << 64)) for _ in range(1024)))]
    path = os.path.join(td, "kernels.wasm")
    with open(path, "wb") as f:
        f.write(m.encode())
    jb = args.jit_bench
    rows = []
    for name, iters in (("bench_fe_mul", 200000), ("bench_mul256", 200000), ("bench_sdot", 2000)):
        r = subprocess.run([jb, "--warmup-ms", "50", path, name, "5", str(iters)], capture_output=True, text=True)  # median of 5 calls
        kv = dict(t.split("=", 1) for t in r.stdout.split() if "=" in t)
        jit, interp = int(kv.get("jit_ns", 0)), int(kv.get("interp_ns", 0))
        rows.append((name, iters, jit / iters, interp / iters))
        print(f"  {name:14} jit {jit / iters:9.2f} ns/iter   interpreter {interp / iters:10.2f} ns/iter   "
              f"x{interp / max(jit, 1):.1f}")
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    x86 = platform.machine() in ("x86_64", "AMD64")
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test_x86_64" if x86 else "jit_test"))
    ap.add_argument("--jit-bench", default=os.path.join(REPO, "out", "jit_bench_x86_64" if x86 else "jit_bench"))
    ap.add_argument("--fuzz", type=int, default=2200, help="random fuzz modules (5 functions x 8 calls each)")
    ap.add_argument("--scale", type=int, default=6, help="edge combinations per (depth, sink)")
    ap.add_argument("--kernels", type=int, default=200)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--engines", type=int, default=0, help="modules for the Wasmtime / V8 cross-check")
    ap.add_argument("--engine-reps", type=int, default=140, help="calls of every function per drive()")
    ap.add_argument("--wasmtime", default=shutil.which("wasmtime"))
    ap.add_argument("--node", default=shutil.which("node"))
    ap.add_argument("--only", default="edges,fuzz,kernels")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--json")
    ap.add_argument("--keep", help="directory for the modules of failing calls")
    args = ap.parse_args()
    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
        status = run_all(args, args.keep)
    else:
        # Removed on every exit; pass --keep DIR to keep the modules of failing calls.
        with tempfile.TemporaryDirectory(prefix="cw-wide-") as td:
            status = run_all(args, td)
    sys.exit(status)


def run_all(args, td):
    rng = random.Random(args.seed)
    tally = Tally()
    run = Runner(args.jit_test, td)
    only = set(args.only.split(","))
    t0 = time.time()
    if "edges" in only:
        suite_edges(run, tally, rng, args.scale)
    if "fuzz" in only:
        suite_fuzz(run, tally, rng, args.fuzz)
    if "kernels" in only:
        suite_kernels(run, tally, rng, args.kernels)
    internal = 0
    if args.engines:
        internal = suite_engines(run, tally, rng, args.engines, args, td)
    print(f"=== wide-arithmetic JIT vs interpreter ({os.path.basename(args.jit_test)}, {platform.machine()}) ===")
    total = agree = 0
    for name, s in tally.suites.items():
        print(f"  {name:9} calls={s['calls']:7} agree={s['agree']:7}")
        total += s["calls"]
        agree += s["agree"]
    if internal:
        print(f"  (engine cross-check: {internal} calls inside drive(), hashed)")
    print(f"  TOTAL     calls={total} agree={agree} disagreements={total - agree}  ({time.time() - t0:.0f} s)")
    for f in tally.failures[:20]:
        print("  FAIL", f[:600])
    rows = bench(args, td) if args.bench else []
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"machine": platform.machine(), "suites": tally.suites, "total": total, "agree": agree,
                       "engine_internal_calls": internal, "bench": rows}, f, indent=1)
    if total != agree and not args.keep:
        print("  (rerun with --keep DIR to keep the modules of the failing calls)")
    return 0 if total == agree and total > 0 else 1


if __name__ == "__main__":
    main()
