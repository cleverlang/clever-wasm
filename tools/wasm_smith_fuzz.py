#!/usr/bin/env python3
"""Differential fuzzing of cleverWASM on modules from `wasm-tools smith`.

    tools/wasm_smith_fuzz.py [--arch arm64|x86_64] [--count 50000] [--start 0] [--jobs N] [--cpus 0,1,3]
                             [--seed TEXT] [--no-asan] [--wasmtime PATH] [--profiles mvp,gc,...]
                             [--keep DIR] [--tmp DIR] [--continuous]
                             [--raw-nans]
    tools/wasm_smith_fuzz.py --planted [--count 10000]

Module i is a pure function of (--seed, i), so any reported index can be regenerated with
`--start i --count 1 --keep DIR`. For each module:

  1. `clever_wasm_validate` must accept it: wasm-smith only emits valid modules. Documented capacity
     limits (status 145, 146, 22..24) are counted separately, every other refusal is a finding.
  2. Exported functions are called with up to four argument vectors each, until the module has had 24
     calls, on fresh instances, by
     the verified interpreter and by the JIT of this machine (tests/fuzz/smith_diff.c). Status, results,
     linear memory, memory size and all globals must be bit-identical, after traps too.
  3. The same calls run in V8 (tests/fuzz/smith_v8.mjs, node) and are compared with the
     interpreter: trap class, results, memory 0 (CRC-32), page count and exported numeric globals.
  4. With --wasmtime, the same calls run in Wasmtime (tools/smith_wast.py, `wasmtime wast`) with the
     same comparisons, also for v128 signatures and the `preview` profile, which V8 cannot do.
  5. One mutant of the module (1..4 changed bytes) is only validated; the verdict is compared with
     V8 and, when the two differ, with `wasm-tools validate`.
  6. Steps 1, 2 and 5 run again in an ASan + UBSan build of the generated C and the JIT host.

Half of the modules with a 32-bit memory are warmed (see `warm`): the start of the memory holds random
bytes, and loads and stores use small addresses and offsets. As generated, almost every access is
skipped by a bounds guard or reads a zero, and a load with the wrong sign extension goes unseen.

A difference from V8 or Wasmtime is rechecked after every demote / promote (scalar and vector) in the module got the NaN
canonicalization that wasm-smith gives all other float instructions: the payload of those NaNs is
unspecified, so a difference that this removes is counted under `v8_nan_payload` /
`wasmtime_nan_payload`, not reported. The interpreter and the JIT must agree without it, on both
architectures: both return the NaN of the hardware (src/nan_ops.clvr).

With --raw-nans wasm-smith canonicalizes nothing and only steps 1, 2, 5 and 6 run: the NaN of every
float instruction is then compared between the interpreter and the JIT.
The same recheck puts an explicit alignment test before memory.atomic.notify: at an unaligned address
beyond 2^32 Wasmtime reports the other of the two traps (`wasmtime_unaligned_and_out_of_bounds`).

With --continuous, rounds of --count modules follow each other (the index keeps rising) until ^C or
the first round with a finding.

--planted measures what step 2 finds: each single-instruction error of tests/fuzz/smith_mutants.json
for this architecture is built into a copy of the JIT and --count modules run on it. It fails unless
every error is reported. Needs CLEVER_BIN, or the C that --planted-emit wrote on another machine.

Not compared, and counted: calls on which the fuel-metered interpreter runs out of fuel; V8 on
v128 signatures, relaxed SIMD values and proposals V8 lacks; resource-limit traps; mutants that mix
legacy and standard exception handling (refused by design, status 154).

Needs: the generated C of the JIT and the interpreter, in out/jit for arm64 (tools/build_jit_bin.sh)
or out/jit_x86_64 for x86_64 (`tools/build_cli.sh --emit-x86` where CleverLang is installed, then copy
the directory); wasm-tools ($WASM_TOOLS or PATH); node
($NODE or PATH, optional). Writes out/fuzz/summary.json; failing modules go to out/fuzz/findings/.
Exit status 0 iff there is no finding.
"""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
import pathlib
import platform
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time

import smith_wast

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "out" / "fuzz"
# arch: directory and name of the generated JIT C, its CleverLang entry, host runtime, compiler flag
ARCHS = {
    "arm64": ("out/jit", "cw_jit", "src/jit_api.clvr", ["jit/jit_host.c", "jit/jit_cache.c"], "-mcpu=native"),
    "x86_64": ("out/jit_x86_64", "cw_jit_x86_64", "src/jit_x86_64_api.clvr",
               ["jit/jit_host_x86_64.c", "jit/jit_cache_x86_64.c"], "-march=native"),
}
HOST_ARCH = {"aarch64": "arm64", "amd64": "x86_64"}.get(platform.machine().lower(), platform.machine().lower())
BATCH = 40
NUMERIC = {0x7F: "i", 0x7E: "l", 0x7D: "f", 0x7C: "d"}
CAPACITY = {22, 23, 24, 145, 146}
MIXED_EH = 154  # cleverWASM refuses legacy and standard exception handling in one module, by design
RESOURCE_TRAPS = {5, 6, 7, 15, 28}
MASK = {"i": 0xFFFFFFFF, "f": 0xFFFFFFFF}

BASE = ["--ensure-termination", "--fuel", "1000", "--export-everything", "true", "--canonicalize-nans", "true",
        "--memory-max-size-required", "true", "--table-max-size-required", "true", "--max-memory32-bytes", "1048576",
        "--max-memory64-bytes", "1048576", "--max-table-elements", "1000", "--generate-custom-sections", "true",
        "--compact-imports-enabled", "false", "--custom-descriptors-enabled", "false",
        "--shared-everything-threads-enabled", "false", "--acquire-release-atomics-enabled", "false",
        "--multibyte-array-access-enabled", "false", "--branch-hinting-enabled", "false",
        "--min-funcs", "4", "--max-funcs", "24", "--min-types", "3", "--min-exports", "1"]
FEATURES = ["simd", "relaxed-simd", "reference-types", "tail-call", "gc", "exceptions", "memory64", "threads",
            "wide-arithmetic", "extended-const", "custom-page-sizes"]


def config(on, *extra):
    flags = list(BASE)
    for name in FEATURES:
        flags += [f"--{name}-enabled", "true" if name in on else "false"]
    return flags + (list(extra) if "--max-imports" in extra else ["--max-imports", "0", *extra])


# name: (weight, flags, compare with V8, host imports)
PROFILES = {
    "mvp": (46, config([], "--min-memories", "1", "--max-memories", "1", "--max-tables", "1"), True, False),
    "imports": (12, config([], "--min-memories", "1", "--max-memories", "1", "--max-imports", "6", "--min-imports", "1"), True, True),
    "wasm2": (14, config(["simd", "reference-types", "tail-call"], "--max-memories", "1", "--max-tables", "4"), True, False),
    "gc": (12, config(["reference-types", "tail-call", "gc", "exceptions", "extended-const", "simd"], "--max-memories", "1"), True, False),
    "memory64": (7, config(["reference-types", "memory64", "extended-const", "tail-call"], "--min-memories", "1",
                            "--max-memories", "3"), True, False),
    "threads": (4, config(["threads", "reference-types"], "--min-memories", "1", "--max-memories", "1"), True, False),
    "preview": (5, config(["simd", "relaxed-simd", "wide-arithmetic", "custom-page-sizes", "memory64", "extended-const"],
                          "--min-memories", "1", "--max-memories", "2"), False, False),
}
IMPORT_WAT = """(module
  (import "env" "a" (func)) (import "env" "b" (func (param i32) (result i32)))
  (import "env" "c" (func (param i64 i32) (result i64))) (import "env" "d" (func (param f64 f32) (result f64)))
  (import "env" "e" (func (param i32 i64 f32 f64))) (import "env" "g" (func (param i32) (result i32 i64)))
  (import "env" "h" (func (result f32))))"""

INTERESTING = {
    "i": [0, 1, 2, 7, 31, 32, 255, 256, 65535, 65536, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFE, 1 << 20],
    "l": [0, 1, 63, 64, 255, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 1 << 32, (1 << 63) - 1, 1 << 63, (1 << 64) - 1],
    "f": [0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x4F000000, 0xCF000000,
          0x4F800000, 1, 0x7F7FFFFF, 0x3F000000, 0x40200000],
    "d": [0, 1 << 63, 0x3FF0000000000000, 0xBFF0000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
          0x7FF8000000000000, 0x41E0000000000000, 0xC1E0000000200000, 0x43E0000000000000, 1, 0x3FE0000000000000],
}


HEAPS = {0x70: "func", 0x73: "func", 0x6F: "extern", 0x72: "extern", 0x69: "exn", 0x74: "exn"}  # else "any"


class Reader:
    """Just enough of the binary format to find signatures, exports, imports and global types."""

    def __init__(self, data):
        self.b, self.p = data, 0
        self.heap = None  # of the last reference type: a hierarchy name or a type index

    def byte(self):
        self.p += 1
        return self.b[self.p - 1]

    def leb(self, signed=False):
        v = s = 0
        while True:
            c = self.byte()
            v |= (c & 127) << s
            s += 7
            if c < 128:
                return v - (1 << s) if signed and c & 64 else v

    def name(self):
        n = self.leb()
        self.p += n
        return self.b[self.p - n:self.p]

    def valtype(self):
        """i l f d v, r (nullable reference) or n (non-null reference)."""
        c = self.byte()
        if c in NUMERIC:
            return NUMERIC[c]
        if c == 0x7B:
            return "v"
        self.heap = HEAPS.get(c, "any")
        if c in (0x63, 0x64):
            h = self.leb(True)
            self.heap = h if h >= 0 else HEAPS.get(h & 127, "any")
            return "r" if c == 0x63 else "n"
        return "r"  # abstract reference shorthands, and packed storage types (never in a signature)

    def limits(self):
        """(minimum, 64-bit, shared, has a custom page size)"""
        flags = self.byte()
        low = self.leb()
        if flags & 1:
            self.leb()
        if flags & 8:
            self.leb()
        return low, bool(flags & 4), bool(flags & 2), bool(flags & 8)

    def const_expr(self):
        while True:
            op = self.byte()
            if op == 0x0B:
                return
            if op in (0x41, 0x42):
                self.leb(True)
            elif op == 0x43:
                self.p += 4
            elif op == 0x44:
                self.p += 8
            elif op in (0x23, 0xD2):
                self.leb()
            elif op == 0xD0:
                self.leb(True)
            elif op == 0xFD:
                self.leb()
                self.p += 16
            elif op == 0xFB:
                sub = self.leb()
                if sub in (0, 1, 6, 7):
                    self.leb()
                elif sub == 8:
                    self.leb(), self.leb()

    def comptype(self, types, heaps):
        form = self.byte()
        if form in (0x4F, 0x50):
            for _ in range(self.leb()):
                self.leb()
            form = self.byte()
        heaps.append([])
        if form == 0x60:
            params = ""
            for _ in range(self.leb()):
                params += self.valtype()
                heaps[-1].append(self.heap if params[-1] in "rn" else None)
            types.append((params, "".join(self.valtype() for _ in range(self.leb()))))
        else:
            for _ in range(self.leb() if form == 0x5F else 1):
                self.valtype(), self.byte()
            types.append(None)


def describe(data):
    r = Reader(data)
    r.p = 8
    types, heaps, funcs, func_heaps, imports, mems, globs, exports = [], [], [], [], [], [], [], []
    while r.p < len(data):
        sec, size = r.byte(), r.leb()
        end = r.p + size
        if sec == 1:
            for _ in range(r.leb()):
                if data[r.p] == 0x4E:
                    r.p += 1
                    for _ in range(r.leb()):
                        r.comptype(types, heaps)
                else:
                    r.comptype(types, heaps)
        elif sec == 2:
            for _ in range(r.leb()):
                mod, name, kind = r.name().decode(), r.name().decode(), r.byte()
                if kind != 0:
                    raise ValueError("only functions are imported")
                t = r.leb()
                funcs.append(types[t])
                func_heaps.append(heaps[t])
                imports.append([mod, name, *funcs[-1]])
        elif sec == 3:
            for _ in range(r.leb()):
                t = r.leb()
                funcs.append(types[t])
                func_heaps.append(heaps[t])
        elif sec == 5:
            mems = [r.limits() for _ in range(r.leb())]
        elif sec == 6:
            for _ in range(r.leb()):
                globs.append(r.valtype())
                r.p += 1
                r.const_expr()
        elif sec == 7:
            for _ in range(r.leb()):
                name = r.name()
                exports.append((name, r.byte(), r.leb()))
        r.p = end
    top = lambda h: h if not isinstance(h, int) else "any" if types[h] is None else "func"
    return funcs, [list(map(top, h)) for h in func_heaps], imports, mems, globs, exports


def rng_for(seed, i, what):
    return random.Random(hashlib.sha256(f"{seed}:{i}:{what}".encode()).digest())


def pick_profile(seed, i, names):
    return rng_for(seed, i, "profile").choices(names, [PROFILES[n][0] for n in names])[0]


def smith(opts, i, profile, path, tmp):
    rng = rng_for(opts.seed, i, "input")
    data = hashlib.shake_256(f"{opts.seed}:{i}".encode()).digest(rng.choice([1024, 4096, 8192, 16384]))
    flags = PROFILES[profile][1] + ["--max-instructions", str(rng.choice([60, 200, 400, 1000]))]
    if opts.raw_nans:
        flags[flags.index("--canonicalize-nans") + 1] = "false"
    flags += ["--allow-start-export", "true" if rng.random() < 0.2 else "false"]
    # Guarded addresses, divisors and conversions: without them most random functions trap within a
    # few instructions, and a wrong result in the rest of the body is never seen.
    flags += ["--disallow-traps", "true" if rng.random() < 0.7 else "false"]
    if PROFILES[profile][3]:
        flags += ["--available-imports", str(tmp / "imports.wat")]
    p = subprocess.run([opts.wasm_tools, "smith", *flags, "-o", str(path)], input=data, capture_output=True)
    if p.returncode:
        return None
    rng = rng_for(opts.seed, i, "warm")
    if profile not in WARMED or rng.random() >= 0.5:
        return "cold"
    text = subprocess.run([opts.wasm_tools, "print", str(path)], capture_output=True).stdout.decode()
    wat = path.with_suffix(".wat")
    wat.write_text(warm(text, rng))
    subprocess.run([opts.wasm_tools, "parse", str(wat), "-o", str(path)], check=True)
    return "warm"


WARMED = {"mvp", "imports", "wasm2", "gc", "threads"}  # profiles with at most one, 32-bit memory
WARM_BYTES = 8192
ACCESS = re.compile(r"([ifv]\d+)\.(load|store)(\w*)(?: offset=(\d+))?( align=\d+)?")
MEMORY = re.compile(r"\(memory \(;0;\) (\d+)")


def access_size(valtype, kind):
    """Bytes of a memory access: load8_s, store16, load32x2_u, load64_zero, ..."""
    m = re.match(r"(\d+)(?:x(\d+))?", kind)
    return int(m[1]) * int(m[2] or 1) // 8 if m else int(valtype[1:]) // 8


def warm(text, rng):
    """Make the memory accesses of a printed module observable.

    The first WARM_BYTES of memory 0 get random bytes from an active data segment; the offsets of loads
    and stores become small, often 0; and their addresses are masked. With --disallow-traps, wasm-smith
    guards an access at address local $a with `memory.size * 65536 > offset + size + $a`: the mask then
    goes before the `local.set $a`, and the constant of the guard is adjusted. The address of an
    unguarded store is under its operand and stays as it is. Any such module is still valid."""
    s = [x.strip() for x in text.split("\n")]
    before = {}
    for i, line in enumerate(s):
        m = ACCESS.fullmatch(line)
        if not m:
            continue
        valtype, kind, rest, old, align = m.groups()
        size, old = access_size(valtype, rest), int(old or 0)
        new = rng.choice([0, 0, 0, 0, rng.randrange(1, 32), rng.randrange(256), rng.randrange(4096), old])
        mask = f"i32.const {rng.choice([0x3F, 0xFF, 0xFF8, 0xFFF, 0xFFC])} i32.and"
        guard = next((k for k in range(i - 7, max(1, i - 24), -1) if s[k:k + 3] == ["memory.size", "i32.const 65536", "i32.mul"]), None)
        if guard is not None and s[guard + 3] == f"i32.const {old + size}" and s[guard + 4].startswith("local.get "):
            s[guard + 3] = f"i32.const {new + size}"
            address = s[guard + 4].replace("get", "set")
            at = next((k for k in range(guard - 1, max(0, guard - 4), -1) if s[k] == address), None)
            if at is not None:
                before[at] = mask
        elif kind == "load":
            before[i] = mask
        s[i] = f"{valtype}.{kind}{rest} offset={new}{align or ''}"
    out = "\n".join(f"{before[i]}\n{x}" if i in before else x for i, x in enumerate(s))
    m = MEMORY.search(out)
    if m and int(m[1]):
        at = out.rindex(")")
        out = f"{out[:at]}(data (i32.const 0) {smith_wast.quote(rng.randbytes(WARM_BYTES))})\n)"
    return out


def mutate(data, rng):
    b = bytearray(data)
    for _ in range(rng.randint(1, 4)):
        at = rng.randrange(8, len(b)) if len(b) > 8 else 0
        kind = rng.randrange(4)
        if kind == 0:
            b[at] = rng.randrange(256)
        elif kind == 1:
            b[at] ^= 1 << rng.randrange(8)
        elif kind == 2:
            b[at] = rng.choice([0, 1, 0x7F, 0x80, 0xFF, 0x0B, 0x70, 0x40])
        else:
            b[at] = (b[at] + rng.choice([1, 255])) & 255
    return bytes(b)


def arg_bits(t, rng):
    if t == "r":
        return (1 << 64) - 1
    v = (rng.choice(INTERESTING[t]) if rng.random() < 0.6 else rng.getrandbits(64)) & MASK.get(t, (1 << 64) - 1)
    if t in "fd" and is_nan(t, v):  # JavaScript does not pass NaN payloads through unchanged
        v = 0x7FC00000 if t == "f" else 0x7FF8000000000000
    return v


def run_driver(exe, plan_lines, tmp, tag, env):
    """Run the C driver; after a crash, record it and go on with the module after the crashing one."""
    out, crashes, lines = [], [], plan_lines
    while lines:
        plan = tmp / f"{tag}.plan"
        plan.write_text("\n".join(lines) + "\n")
        try:
            p = subprocess.run([str(exe), str(plan)], capture_output=True, timeout=600, env=env)
            text, code, err = p.stdout.decode(), p.returncode, p.stderr.decode(errors="replace")
        except subprocess.TimeoutExpired as e:
            text, code, err = (e.stdout or b"").decode(), "timeout", ""
        got = text.splitlines()
        out += got
        if code == 0 and got and got[-1] == "END":
            if err.strip():
                crashes.append({"id": None, "code": 0, "stderr": err[-3000:]})
            break
        last = next((x.split()[1] for x in reversed(got) if x.startswith("B ")), None)
        crashes.append({"id": last, "code": code, "last": got[-1] if got else "", "stderr": err[-3000:]})
        if last is None:
            break
        at = max(k for k, x in enumerate(lines) if x.split()[0] in "MV" and x.split()[1] == last)
        lines = lines[at + 1:]
        while lines and lines[0][0] not in "MV":
            lines = lines[1:]
    return out, crashes


V8_TRAPS = [("unreachable", {1}), ("divide by zero", {2}), ("remainder by zero", {2}), ("divide result unrepresentable", {3}),
            ("float unrepresentable in integer range", {3}), ("memory access out of bounds", {4, 14}), ("data segment", {4}),
            ("null function", {8, 9, 10, 18}), ("table index is out of bounds", {8, 11}), ("function signature", {9, 10}),
            ("null", {9, 10, 13, 18}), ("illegal cast", {19}), ("array", {27, 4, 11, 28}), ("operation does not support unaligned", {4, 14}),
            ("table", {8, 11}), ("element segment", {11}), ("exception", {12}), ("Atomics.wait", {16}), ("unaligned", {4, 14})]


def v8_trap_matches(error, status):
    for text, codes in V8_TRAPS:
        if text in error:
            return status in codes
    return False


def is_nan(t, v):
    return (v & 0x7FFFFFFF) > 0x7F800000 if t == "f" else (v & ((1 << 63) - 1)) > 0x7FF << 52


def same_value(t, ours, theirs):
    """`ours` is an int from the C driver, `theirs` the V8 text."""
    if t == "r":
        return (ours == (1 << 64) - 1) == (theirs == "null")
    v = int(theirs, 16)
    return ours == v or (t in "fd" and is_nan(t, ours) and is_nan(t, v))


def fields(line):
    d = {}
    for w in line.split()[2:]:
        k, _, v = w.partition("=")
        d[k] = v
    return d


def validate_reference(opts, path):
    feats = "all,-custom-descriptors,-shared-everything-threads,-compact-imports,-component-model,-memory-control"
    return subprocess.run([opts.wasm_tools, "validate", "--features", feats, str(path)], capture_output=True).returncode == 0


def read_driver(out, c, found):
    ours, verdict, loaded = {}, {}, {}
    for line in out:
        kind = line.split(" ", 1)[0]
        if kind not in "MVC":
            continue
        ident, f = line.split()[1], fields(line)
        if kind == "V":
            verdict[ident] = int(f["validate"])
        elif kind == "M":
            v = verdict[ident] = int(f["validate"])
            if v:
                c[f"validate_status:{v}"] += 1
                if v not in CAPACITY:
                    found("valid_module_rejected", ident, status=v)
                continue
            loaded[ident] = int(f["load"])
            if f["load"] != f["jit_load"]:
                found("load_disagreement", ident, line=line)
            if loaded[ident]:
                c[f"load_status:{f['load']}"] += 1
                continue
            c["loaded"] += 1
            c[f"compile_status:{f['compile']}"] += 1
            c["functions_native"] += int(f["natives"])
            c["functions_total"] += int(f["funcs"])
        else:
            if "error" in f or "load" in f:
                c["call_not_run"] += 1
                if "DIFF" in f or "error" in f:
                    found("call_setup", ident, line=line)
                continue
            ours[ident] = f
            if f["si"] == "5":
                c["calls_out_of_fuel"] += 1
                continue
            c["calls_compared"] += 1
            c["calls_native"] += f["native"] == "1"
            c["calls_trapped"] += f["si"] != "0"
            c[f"call_status:{f['si']}"] += 1
            if "DIFF" in f:
                found("jit_vs_interpreter", ident, line=line[:1500])
    return ours, verdict, loaded


CANON = """  (func $cw_c32 (param f32) (result f32) f32.const nan local.get 0 local.get 0 local.get 0 f32.ne select)
  (func $cw_c64 (param f64) (result f64) f64.const nan local.get 0 local.get 0 local.get 0 f64.ne select)
"""
# The helpers of the vector forms are added only where used: the others must not need simd128.
CANON_V = """  (func $cw_v32 (param v128) (result v128) v128.const f32x4 nan nan nan nan local.get 0 local.get 0 local.get 0 f32x4.ne v128.bitselect)
  (func $cw_v64 (param v128) (result v128) v128.const f64x2 nan nan local.get 0 local.get 0 local.get 0 f64x2.ne v128.bitselect)
"""


NOTIFY = re.compile(r"memory\.atomic\.notify(?: offset=(\d+))?\n")


def canonical_copy(opts, path, out):
    """Rewrite `path` so that all engines must agree on it exactly; False when there is nothing to rewrite.

    Demote / promote get canonical NaNs. memory.atomic.notify gets an explicit alignment test: at an
    unaligned address beyond 2^32 both traps are due, and Wasmtime reports the bounds."""
    text = subprocess.run([opts.wasm_tools, "print", str(path)], capture_output=True).stdout.decode()
    new = text.replace("f32.demote_f64\n", "f32.demote_f64 call $cw_c32\n").replace("f64.promote_f32\n", "f64.promote_f32 call $cw_c64\n")
    scalar = new
    new = new.replace("f32x4.demote_f64x2_zero\n", "f32x4.demote_f64x2_zero call $cw_v32\n")
    new = new.replace("f64x2.promote_low_f32x4\n", "f64x2.promote_low_f32x4 call $cw_v64\n")
    vector, checks = new != scalar, []

    def check(m):
        offset = int(m[1] or 0) & 3
        checks.append(f"(func $cw_notify{len(checks)} (param i32 i32) (result i32) (if (i32.and (i32.add (local.get 0) (i32.const {offset})) "
                      f"(i32.const 3)) (then unreachable)) ({m[0].strip()} (local.get 0) (local.get 1)))\n")
        return f"call $cw_notify{len(checks) - 1}\n"

    new = NOTIFY.sub(check, new)
    if new == text:
        return False
    at = new.rindex(")")
    wat = out.with_suffix(".wat")
    wat.write_text(new[:at] + (CANON_V if vector else "") + CANON + "".join(checks) + ")\n")
    return subprocess.run([opts.wasm_tools, "parse", str(wat), "-o", str(out)], capture_output=True).returncode == 0


def run_batch(opts, indices):
    c = collections.Counter()
    findings = []
    with tempfile.TemporaryDirectory(prefix="smith-", dir=opts.tmp) as d:
        tmp = pathlib.Path(d)
        (tmp / "imports.wat").write_text(IMPORT_WAT)
        plan, v8plan, info = [], [], {}
        for i in indices:
            profile = pick_profile(opts.seed, i, opts.profile_names)
            path = tmp / f"{i}.wasm"
            made = smith(opts, i, profile, path, tmp)
            if not made:
                c["smith_failed"] += 1
                continue
            c[f"modules_{made}"] += 1
            data = path.read_bytes()
            c["modules"] += 1
            c[f"profile:{profile}"] += 1
            c["bytes"] += len(data)
            funcs, heaps, imports, mems, globs, exports = describe(data)
            rng = rng_for(opts.seed, i, "args")
            at = len(plan)
            plan.append(f"M {i} {path}")
            for k, (_, _, p, r) in enumerate(imports):
                plan.append(f"I {k} {p}:{r}")
            by_index = {x: n for n, kind, x in exports if kind == 0}
            chosen = sorted(by_index)
            rng.shuffle(chosen)
            calls, v8calls = {}, []
            for f in chosen:
                params, results = funcs[f]
                if "n" in params:
                    continue
                for k in range(4):
                    cid = f"{i}.{f}.{k}"
                    raw = []
                    for t in params:
                        raw += [rng.getrandbits(64), rng.getrandbits(64)] if t == "v" else [arg_bits(t, rng)]
                    calls[cid] = (params, results, by_index[f], raw, heaps[f])
                    plan.append(f"C {cid} {by_index[f].hex() or '-'} {' '.join(map(str, raw))}".rstrip())
                    if "v" not in params + results:
                        v8calls.append([cid, by_index[f].decode(), params, results.replace("n", "r"), [f"{x:x}" for x in raw]])
                    if not params:
                        break
                if len(calls) >= 24:
                    break
            mem0 = next((n.decode() for n, kind, x in exports if kind == 2 and x == 0), None)
            exported = {x: n.decode() for n, kind, x in exports if kind == 3}
            gl = [] if "v" in globs else [(x, exported[x], t) for x, t in enumerate(globs) if x in exported and t in "ilfd"]
            info[str(i)] = {"profile": profile, "path": path, "calls": calls, "globals": gl, "plan": plan[at:]}
            if opts.planted:
                continue
            info[str(i)]["imports"] = imports
            # `pages` of the driver counts 64 KiB pages: no comparison with custom page sizes.
            info[str(i)]["memory"] = (mem0, mems[0][1:3]) if mem0 is not None and not mems[0][3] else None
            mutant = tmp / f"{i}m.wasm"
            mutant.write_bytes(mutate(data, rng_for(opts.seed, i, "mutant")))
            plan.append(f"V {i}m {mutant}")
            if PROFILES[profile][2]:
                info[str(i)]["v8"] = {"id": str(i), "path": str(path), "imports": imports, "memory0": mem0,
                               "globals": [[n, t] for _, n, t in gl], "calls": v8calls}
                v8plan.append(info[str(i)]["v8"])
                v8plan.append({"id": f"{i}m", "path": str(mutant), "only_validate": True})

        def found(kind, ident, **detail):
            base = str(ident).split(".")[0]
            findings.append({"kind": kind, "id": str(ident), "profile": info.get(base.rstrip("m"), {}).get("profile"), **detail})
            c[f"finding:{kind}"] += 1
            src = tmp / f"{base}.wasm"
            if src.exists():
                dst = OUT / "findings"
                dst.mkdir(parents=True, exist_ok=True)
                shutil.copy(src, dst / f"{kind}-{base}.wasm")

        env = dict(os.environ)
        out, crashes = run_driver(opts.driver, plan, tmp, "plain", env)
        for x in crashes:
            found("crash", x["id"], **{k: v for k, v in x.items() if k != "id"})
        if opts.asan:
            env["ASAN_OPTIONS"] = "handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1:detect_stack_use_after_return=0"
            env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
            aout, acrashes = run_driver(opts.driver_asan, plan, tmp, "asan", env)
            c["sanitized_lines"] += len(aout)
            for x in acrashes:
                found("sanitizer", x["id"], **{k: v for k, v in x.items() if k != "id"})
            if not crashes and not acrashes and aout != out:
                k = next(k for k, (a, b) in enumerate(zip(aout, out)) if a != b)
                found("sanitized_build_differs", out[k].split()[1], plain=out[k][:400], asan=aout[k][:400])

        suspects, cleared, v8_text = [], {}, ""
        suspect = lambda kind, ident, **d: suspects.append((kind, ident, d))
        ours, verdict, loaded = read_driver(out, c, found)

        if opts.node and v8plan:
            v8_text, err = run_v8(opts, v8plan, tmp)
            if err:
                found("harness", indices[0], stderr=err)
            compare_v8(opts, tmp, v8_text, ours, verdict, loaded, info, c, suspect)
        if opts.wasmtime:
            compare_wasmtime(opts, tmp, v8_text, ours, loaded, info, c, suspect)
        for kind, ident, detail in suspects:
            base = ident.split(".")[0]
            if kind != "mutant_verdict":
                if base not in cleared:
                    cleared[base] = agrees_when_canonical(opts, base, info, tmp)
                if cleared[base]:
                    both = '"unaligned atomic")' in detail.get("directive", "") and "out of bounds memory access" in detail["error"]
                    c["wasmtime_unaligned_and_out_of_bounds" if both else f"{kind.split('_')[0]}_nan_payload"] += 1
                    continue
            found(kind, ident, **detail)
        # The preview profile has no V8 verdict on mutants: ask wasm-tools directly.
        for ident, v in verdict.items():
            if ident.endswith("m") and not PROFILES[info[ident[:-1]]["profile"]][2] and v not in CAPACITY:
                c["mutants_compared"] += 1
                if (v == 0) != validate_reference(opts, tmp / f"{ident}.wasm"):
                    found("mutant_verdict", ident, status=v, reference="wasm-tools")
        if opts.keep:
            for f in tmp.glob("*.wasm"):
                shutil.copy(f, opts.keep)
            (pathlib.Path(opts.keep) / f"{indices[0]}.out").write_text("\n".join(out))
    return c, findings


def run_v8(opts, v8plan, tmp):
    vp = tmp / "v8.json"
    vp.write_text(json.dumps(v8plan))
    p = subprocess.run([opts.node, "--experimental-wasm-exnref", str(ROOT / "tests/fuzz/smith_v8.mjs"), str(vp)],
                       capture_output=True, text=True)
    return p.stdout, p.stderr[-800:] if p.returncode else ""


def agrees_when_canonical(opts, base, info, tmp):
    path = tmp / f"{base}c.wasm"
    if not canonical_copy(opts, info[base]["path"], path):
        return False
    plan = [f"M {base} {path}"] + info[base]["plan"][1:]
    out, crashes = run_driver(opts.driver, plan, tmp, "canon", dict(os.environ))
    again, bad = collections.Counter(), list(crashes)
    note = lambda kind, ident, **d: bad.append((kind, ident, d))
    ours, verdict, loaded = read_driver(out, again, note)
    copy = {base: {**info[base], "path": path}}
    text = err = ""
    if opts.node and "v8" in copy[base]:
        text, err = run_v8(opts, [{**info[base]["v8"], "path": str(path)}], tmp)
        compare_v8(opts, tmp, text, ours, verdict, loaded, copy, again, note)
    if opts.wasmtime:
        compare_wasmtime(opts, tmp, text, ours, loaded, copy, again, note)
    return not bad and not err and again["calls_compared"] > 0


def compare_wasmtime(opts, tmp, v8_text, ours, loaded, info, c, found):
    """Run the calls of the batch in Wasmtime with the interpreter's outcomes as expectations."""
    conversions = {r["call"] for r in map(json.loads, v8_text.splitlines()) if "call" in r and "float unrepresentable" in r.get("error", "")}
    script = smith_wast.Script()
    for ident, m in info.items():
        rc = loaded.get(ident)
        if rc is None or rc in CAPACITY or rc in RESOURCE_TRAPS:
            c["wasmtime_module_not_compared"] += 1
            continue
        if rc and rc not in smith_wast.START_TRAPS:  # every module is valid, so no other status is right
            found("wasmtime_start", ident, error=f"load status {rc}", interpreter=None)
            continue
        c["wasmtime_instantiations_compared"] += 1
        script.module(ident, m["path"], m, rc)
        if rc:
            continue
        for cid, (params, results, export, raw, heaps) in m["calls"].items():
            f = ours.get(cid)
            if not f or int(f["si"]) in RESOURCE_TRAPS or not script.call(cid, m, export, params, results, raw, heaps, f, cid in conversions):
                c["wasmtime_call_not_compared"] += 1

    def passed(ident, lines):
        c["wasmtime_calls_compared"] += ident in ours
        for _, what in lines:
            c[f"wasmtime_checks:{what}"] += what != "harness"

    def failed(ident, what, line, err):
        if what in ("results", "trap") and ("stack overflow" in err or "stack exhausted" in err or "allocation size too large" in err):
            c["wasmtime_resource"] += 1
            return
        if what == "results" and "expected FuncRef { value: None } got ExnRef(Some(" in err:
            c["wasmtime_exnref_not_compared"] += 1  # both are non-null, but `.wast` has no pattern for that
            return
        found(f"wasmtime_{what}", ident, directive=line[-600:], error=err[-900:], interpreter=ours.get(ident))

    if script.blocks:
        smith_wast.run(opts.wasmtime, script, tmp / "batch.wast", passed, failed)


def compare_v8(opts, tmp, text, ours, verdict, loaded, info, c, found):
    for line in text.splitlines():
        r = json.loads(line)
        if "id" in r:
            ident, v = r["id"], verdict.get(r["id"])
            if v is None:
                continue
            if ident.endswith("m"):
                if v in CAPACITY or v == MIXED_EH:
                    c["mutants_mixed_eh" if v == MIXED_EH else "mutants_capacity"] += 1
                    continue
                c["mutants_compared"] += 1
                c["mutants_valid"] += v == 0
                if (v == 0) != r["valid"]:
                    if (v == 0) == validate_reference(opts, tmp / f"{ident}.wasm"):
                        c["mutants_v8_differs_from_spec_tool"] += 1
                    else:
                        found("mutant_verdict", ident, status=v, v8=r.get("error", "valid"))
                continue
            if not r["valid"]:
                c["v8_module_unsupported"] += 1
                continue
            start, rc = r.get("start"), loaded.get(ident)
            if rc is None or rc in CAPACITY or rc in RESOURCE_TRAPS:
                continue
            c["v8_instantiations_compared"] += 1
            if bool(start) != bool(rc) or (start and not v8_trap_matches(start, rc)):
                if start and "Maximum call stack" in start:
                    c["v8_resource"] += 1
                else:
                    found("v8_instantiation", ident, status=rc, v8=start)
            continue
        ident = r["call"]
        f = ours.get(ident)
        if not f:
            continue
        base = info[ident.split(".")[0]]
        status = int(f["si"])
        err = r.get("error")
        if status in RESOURCE_TRAPS or (err and ("Maximum call stack" in err or "too large" in err)):
            c["v8_resource"] += 1
            continue
        if err and "type incompatibility when transforming" in err:
            c["v8_signature_not_callable"] += 1
            continue
        c["v8_calls_compared"] += 1
        if bool(err) != bool(status) or (err and not v8_trap_matches(err, status)):
            found("v8_trap", ident, status=status, v8=err, line=f)
            continue
        results = base["calls"][ident][1]
        res = [int(x, 16) for x in f["res"].split(",") if x]
        if not err and (len(res) != len(results) or not all(map(same_value, results.replace("n", "r"), res, r["res"]))):
            found("v8_results", ident, ours=f["res"], v8=r["res"], types=results)
            continue
        if "mem" in r and (f["mem"], f["pages"]) != (r["mem"], str(r["pages"])):
            found("v8_memory", ident, ours=[f["mem"], f["pages"]], v8=[r["mem"], r["pages"]])
            continue
        g = [int(x, 16) for x in f["globals"].split(",") if x]
        if not all(same_value(t, g[x], v) for (x, _, t), v in zip(base["globals"], r["globals"])):
            found("v8_globals", ident, ours=f["globals"], v8=r["globals"])


def compile_c(output, sources, objects, flags, gen):
    """Compile and link `sources` unless `output` is newer than all of them."""
    inputs = [ROOT / x for x in [*sources, *objects]]
    if output.exists() and all(x.stat().st_mtime < output.stat().st_mtime for x in inputs):
        return output
    output.parent.mkdir(parents=True, exist_ok=True)
    cc = [os.environ.get("CC", "clang"), "-std=c11", f"-I{gen}", "-Ijit", "-Wall", "-Wextra", "-Wno-unknown-warning-option",
          "-Wno-pass-failed", "-Wno-unused-function", "-Wno-unused-label", "-Wno-unused-variable", "-Wno-unused-but-set-variable"]
    link = ["-c"] if output.suffix == ".o" else ["-lz", "-lm", "-lpthread"]
    subprocess.run([*cc, *flags, *map(str, inputs), *link, "-o", str(output)], cwd=ROOT, check=True)
    return output


def build(opts):
    gen, jit, _, host, cpu = ARCHS[opts.arch]
    generated = [f"{gen}/cw_interp.c", f"{gen}/{jit}.c"]
    if not all((ROOT / f"{c[:-2]}{x}").exists() for c in generated for x in (".c", ".h")):
        sys.exit(f"wasm_smith_fuzz: no generated C in {gen}; see --help")
    driver = "tests/fuzz/smith_diff.c"
    objects = [compile_c(OUT / opts.arch / f"{pathlib.Path(c).stem}.o", [c], [], ["-O2", cpu], gen) for c in generated]
    opts.driver = OUT / opts.arch / "smith_diff"
    if not opts.planted:
        compile_c(opts.driver, [driver, *host], objects, ["-O2", cpu], gen)
    opts.driver_asan = OUT / opts.arch / "smith_diff_asan"
    if opts.asan:
        flags = ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined", cpu]
        # The JIT C is 20 MB of large functions: use-after-scope instrumentation makes the compiler need
        # more than 13 GB for it. Without, it is 3 GB; every other check stays on.
        jit_flags = [*flags, "-gline-tables-only", "-fno-sanitize-address-use-after-scope"]
        sanitized = [compile_c(OUT / opts.arch / f"asan_{pathlib.Path(c).stem}.o", [c], [], f, gen) for c, f in zip(generated, (flags, jit_flags))]
        compile_c(opts.driver_asan, [driver, *host], sanitized, flags, gen)


def planted_bugs(opts):
    """Run --count modules on each single-instruction error; 0 iff step 2 reports every one."""
    gen, jit, entry, host, cpu = ARCHS[opts.arch]
    bugs = [b for b in json.loads((ROOT / "tests/fuzz/smith_mutants.json").read_text()) if b["arch"] == opts.arch]
    if opts.only:
        bugs = [b for b in bugs if b["name"] in opts.only.split(",")]
    compiler = os.environ.get("CLEVER_BIN")
    missed, rows = [], []
    for bug in bugs:
        d = OUT / "planted" / opts.arch / bug["name"]
        c_file = d / f"{jit}.c"
        if compiler:
            with tempfile.TemporaryDirectory(prefix="planted-", dir=opts.tmp) as t:
                src = pathlib.Path(t) / "src"
                shutil.copytree(ROOT / "src", src)
                for e in bug["edits"]:
                    f = pathlib.Path(t) / e["file"]
                    text = f.read_text()
                    if text.count(e["target"]) != 1:
                        sys.exit(f"wasm_smith_fuzz: {bug['name']}: {e['target']!r} is in {e['file']} {text.count(e['target'])} times, not once")
                    f.write_text(text.replace(e["target"], e["replacement"]))
                d.mkdir(parents=True, exist_ok=True)
                subprocess.run([compiler, "c", entry, "--require-noabort", "-o", str(c_file)], cwd=t, check=True, capture_output=True)
        elif not c_file.exists():
            sys.exit(f"wasm_smith_fuzz: {c_file} is missing and CLEVER_BIN is not set")
        if opts.planted_emit:
            print(f"emitted {c_file.relative_to(ROOT)}", flush=True)
            continue
        if c_file.read_bytes() == (ROOT / gen / f"{jit}.c").read_bytes():
            sys.exit(f"wasm_smith_fuzz: {bug['name']} does not change the generated C")
        obj = compile_c(d / f"{jit}.o", [c_file], [], ["-O1", cpu], gen)
        opts.driver = compile_c(d / "smith_diff", ["tests/fuzz/smith_diff.c", *host], [OUT / opts.arch / "cw_interp.o", obj], ["-O2", cpu], gen)
        total, findings = run_all(opts, quiet=True)
        hits = {str(f["id"]).split(".")[0] for f in findings if f["kind"] in ("jit_vs_interpreter", "crash", "load_disagreement")}
        first = min(map(int, hits)) if hits else None
        rows.append({"name": bug["name"], "modules": total["modules"], "reported": len(hits), "first": first})
        print(f"{bug['name']:28} {len(hits):6} of {total['modules']} modules" + (f", first {first}" if hits else "  MISSED"), flush=True)
        if not hits:
            missed.append(bug["name"])
    if opts.planted_emit:
        return 0
    (OUT / f"planted-{opts.arch}.json").write_text(json.dumps({"seed": opts.seed, "count": opts.count, "bugs": rows}, indent=1) + "\n")
    print(f"planted bugs: {len(bugs) - len(missed)}/{len(bugs)} reported" + (f"; missed: {', '.join(missed)}" if missed else ""))
    return 1 if missed else 0


def run_all(opts, quiet=False):
    total, findings, t0 = collections.Counter(), [], time.time()
    batches = [list(range(i, min(i + BATCH, opts.start + opts.count))) for i in range(opts.start, opts.start + opts.count, BATCH)]
    with concurrent.futures.ProcessPoolExecutor(opts.jobs) as pool:
        for k, job in enumerate(concurrent.futures.as_completed([pool.submit(run_batch, opts, b) for b in batches]), 1):
            try:
                c, f = job.result()
            except BaseException:
                pool.shutdown(cancel_futures=True)
                raise
            total += c
            findings += f
            if not quiet and (k % 50 == 0 or k == len(batches)):
                print(f"{total['modules']} modules, {total['calls_compared']} calls, {len(findings)} findings, {time.time() - t0:.0f}s", flush=True)
    return total, sorted(findings, key=lambda f: (f["kind"], str(f["id"])))


def campaign(opts):
    version = lambda *cmd: subprocess.run(cmd, capture_output=True, text=True).stdout.strip()
    t0 = time.time()
    total, findings = run_all(opts)
    summary = {"arch": opts.arch, "seed": opts.seed, "start": opts.start, "count": opts.count, "profiles": opts.profile_names,
               "wasm_tools": version(opts.wasm_tools, "--version"),
               "v8": version(opts.node, "-p", "process.versions.v8") if opts.node else None,
               "wasmtime": version(opts.wasmtime, "--version") if opts.wasmtime else None, "sanitizers": opts.asan,
               "seconds": round(time.time() - t0), "counters": dict(sorted(total.items())), "findings": findings}
    pathlib.Path(opts.summary).write_text(json.dumps(summary, indent=1) + "\n")
    print(json.dumps(summary["counters"], indent=1))
    for f in findings[:20]:
        print("FINDING", json.dumps(f)[:600])
    print(f"wasm_smith_fuzz: {total['modules']} modules, {len(findings)} findings")
    return 1 if findings else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--count", type=int, default=50000)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--arch", choices=ARCHS, default=HOST_ARCH, help="the JIT to test: it must be this machine's")
    ap.add_argument("--jobs", type=int, help="default: the CPUs of --cpus, else all but two")
    ap.add_argument("--cpus", help="run only on these CPUs, e.g. 0,1,3 (Linux)")
    ap.add_argument("--seed", default="cleverwasm-1")
    ap.add_argument("--profiles", default=",".join(PROFILES))
    ap.add_argument("--no-asan", dest="asan", action="store_false")
    ap.add_argument("--wasmtime", metavar="PATH", help="also compare with this wasmtime command")
    ap.add_argument("--no-v8", dest="v8", action="store_false")
    ap.add_argument("--raw-nans", action="store_true", help="no NaN canonicalization; interpreter against JIT only")
    ap.add_argument("--planted", action="store_true", help="check that errors planted in the JIT are found")
    ap.add_argument("--planted-emit", action="store_true", help="only write the C of the planted errors")
    ap.add_argument("--only", help="names of planted errors to run")
    ap.add_argument("--tmp", help="directory for temporary files")
    ap.add_argument("--keep", help="copy every generated module and the driver output here")
    ap.add_argument("--summary", default=str(OUT / "summary.json"))
    ap.add_argument("--continuous", action="store_true", help="repeat with rising indices until ^C or a finding")
    opts = ap.parse_args()
    opts.wasm_tools = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools") or sys.exit("wasm_smith_fuzz: wasm-tools not found")
    opts.node = (os.environ.get("NODE") or shutil.which("node")) if opts.v8 else None
    if opts.planted_emit:
        return planted_bugs(opts)
    if opts.arch != HOST_ARCH:
        sys.exit(f"wasm_smith_fuzz: --arch {opts.arch} needs an {opts.arch} machine, this one is {HOST_ARCH}")
    if opts.cpus:
        os.sched_setaffinity(0, set(map(int, opts.cpus.split(","))))
    opts.jobs = opts.jobs or (len(opts.cpus.split(",")) if opts.cpus else max(1, (os.cpu_count() or 2) - 2))
    if opts.tmp:
        os.makedirs(opts.tmp, exist_ok=True)
        tempfile.tempdir = os.environ["TMPDIR"] = os.path.abspath(opts.tmp)
    if opts.raw_nans:
        opts.node = opts.wasmtime = None
    if opts.planted:
        opts.node = opts.wasmtime = None
        opts.asan = False
    opts.profile_names = opts.profiles.split(",")
    if opts.keep:
        os.makedirs(opts.keep, exist_ok=True)
    build(opts)
    if opts.planted:
        return planted_bugs(opts)
    if opts.wasmtime:
        with tempfile.TemporaryDirectory(prefix="smith-") as d:
            err = smith_wast.self_test(opts.wasmtime, pathlib.Path(d))
        if err:
            sys.exit(f"wasm_smith_fuzz: {err}")
    while True:
        status = campaign(opts)
        if status or not opts.continuous:
            return status
        opts.start += opts.count


if __name__ == "__main__":
    sys.exit(main())
