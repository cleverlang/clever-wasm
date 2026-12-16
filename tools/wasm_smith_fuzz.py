#!/usr/bin/env python3
"""Differential fuzzing of cleverWASM on modules from `wasm-tools smith`.

    tools/wasm_smith_fuzz.py [--count 50000] [--start 0] [--jobs N] [--seed TEXT] [--no-asan]
                             [--profiles mvp,gc,...] [--keep DIR] [--continuous]

Module i is a pure function of (--seed, i), so any reported index can be regenerated with
`--start i --count 1 --keep DIR`. For each module:

  1. `clever_wasm_validate` must accept it: wasm-smith only emits valid modules. Documented capacity
     limits (status 145, 146, 22..24) are counted separately, every other refusal is a finding.
  2. Exported functions are called with up to four argument vectors each, until the module has had 24
     calls, on fresh instances, by
     the verified interpreter and by the ARM64 JIT (tests/fuzz/smith_diff.c). Status, results,
     linear memory, memory size and all globals must be bit-identical, after traps too.
  3. The same calls run in V8 (tests/fuzz/smith_v8.mjs, node) and are compared with the
     interpreter: trap class, results, memory 0 (CRC-32), page count and exported numeric globals.
  4. One mutant of the module (1..4 changed bytes) is only validated; the verdict is compared with
     V8 and, when the two differ, with `wasm-tools validate`.
  5. Steps 1, 2 and 4 run again in an ASan + UBSan build of the generated C and the JIT host.

A difference from V8 is rechecked after every demote / promote (scalar and vector) in the module got the NaN
canonicalization that wasm-smith gives all other float instructions: the payload of those NaNs is
unspecified (cleverWASM returns the canonical one), so a difference that this removes is counted
under `v8_nan_payload`, not reported.

With --continuous, rounds of --count modules follow each other (the index keeps rising) until ^C or
the first round with a finding.

Not compared, and counted: calls on which the fuel-metered interpreter runs out of fuel; V8 on
v128 signatures, relaxed SIMD values and proposals V8 lacks; resource-limit traps; mutants that mix
legacy and standard exception handling (refused by design, status 154).

Needs: tools/build_jit_bin.sh output in out/ (run it first), wasm-tools ($WASM_TOOLS or PATH), node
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
import random
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "out" / "fuzz"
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


class Reader:
    """Just enough of the binary format to find signatures, exports, imports and global types."""

    def __init__(self, data):
        self.b, self.p = data, 0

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
        if c in (0x63, 0x64):
            self.leb(True)
            return "r" if c == 0x63 else "n"
        return "r"  # abstract reference shorthands, and packed storage types (never in a signature)

    def limits(self):
        flags = self.byte()
        self.leb()
        if flags & 1:
            self.leb()
        if flags & 8:
            self.leb()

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

    def comptype(self, types):
        form = self.byte()
        if form in (0x4F, 0x50):
            for _ in range(self.leb()):
                self.leb()
            form = self.byte()
        if form == 0x60:
            types.append(tuple("".join(self.valtype() for _ in range(self.leb())) for _ in range(2)))
        else:
            for _ in range(self.leb() if form == 0x5F else 1):
                self.valtype(), self.byte()
            types.append(None)


def describe(data):
    r = Reader(data)
    r.p = 8
    types, funcs, imports, mems, globs, exports = [], [], [], 0, [], []
    while r.p < len(data):
        sec, size = r.byte(), r.leb()
        end = r.p + size
        if sec == 1:
            for _ in range(r.leb()):
                if data[r.p] == 0x4E:
                    r.p += 1
                    for _ in range(r.leb()):
                        r.comptype(types)
                else:
                    r.comptype(types)
        elif sec == 2:
            for _ in range(r.leb()):
                mod, name, kind = r.name().decode(), r.name().decode(), r.byte()
                if kind != 0:
                    raise ValueError("only functions are imported")
                funcs.append(types[r.leb()])
                imports.append([mod, name, *funcs[-1]])
        elif sec == 3:
            funcs += [types[r.leb()] for _ in range(r.leb())]
        elif sec == 5:
            mems = r.leb()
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
    return funcs, imports, mems, globs, exports


def rng_for(seed, i, what):
    return random.Random(hashlib.sha256(f"{seed}:{i}:{what}".encode()).digest())


def pick_profile(seed, i, names):
    return rng_for(seed, i, "profile").choices(names, [PROFILES[n][0] for n in names])[0]


def smith(opts, i, profile, path, tmp):
    rng = rng_for(opts.seed, i, "input")
    data = hashlib.shake_256(f"{opts.seed}:{i}".encode()).digest(rng.choice([1024, 4096, 8192, 16384]))
    flags = PROFILES[profile][1] + ["--max-instructions", str(rng.choice([60, 200, 400, 1000]))]
    flags += ["--allow-start-export", "true" if rng.random() < 0.2 else "false"]
    # Guarded addresses, divisors and conversions: without them most random functions trap within a
    # few instructions, and a wrong result in the rest of the body is never seen.
    flags += ["--disallow-traps", "true" if rng.random() < 0.7 else "false"]
    if PROFILES[profile][3]:
        flags += ["--available-imports", str(tmp / "imports.wat")]
    p = subprocess.run([opts.wasm_tools, "smith", *flags, "-o", str(path)], input=data, capture_output=True)
    return p.returncode == 0, p.stderr.decode(errors="replace")[-300:]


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
)
"""
# The helpers of the vector forms are added only where used: the others must not need simd128.
CANON_V = """  (func $cw_v32 (param v128) (result v128) v128.const f32x4 nan nan nan nan local.get 0 local.get 0 local.get 0 f32x4.ne v128.bitselect)
  (func $cw_v64 (param v128) (result v128) v128.const f64x2 nan nan local.get 0 local.get 0 local.get 0 f64x2.ne v128.bitselect)
"""


def canonical_copy(opts, path, out):
    """Rewrite `path` with canonical NaNs after demote / promote; False when it has neither."""
    text = subprocess.run([opts.wasm_tools, "print", str(path)], capture_output=True).stdout.decode()
    new = text.replace("f32.demote_f64\n", "f32.demote_f64 call $cw_c32\n").replace("f64.promote_f32\n", "f64.promote_f32 call $cw_c64\n")
    scalar = new
    new = new.replace("f32x4.demote_f64x2_zero\n", "f32x4.demote_f64x2_zero call $cw_v32\n")
    new = new.replace("f64x2.promote_low_f32x4\n", "f64x2.promote_low_f32x4 call $cw_v64\n")
    if new == text:
        return False
    at = new.rindex(")")
    wat = out.with_suffix(".wat")
    wat.write_text(new[:at] + (CANON_V if new != scalar else "") + CANON)
    return subprocess.run([opts.wasm_tools, "parse", str(wat), "-o", str(out)], capture_output=True).returncode == 0


def run_batch(opts, indices):
    c = collections.Counter()
    findings = []
    with tempfile.TemporaryDirectory(prefix="smith-") as d:
        tmp = pathlib.Path(d)
        (tmp / "imports.wat").write_text(IMPORT_WAT)
        plan, v8plan, info = [], [], {}
        for i in indices:
            profile = pick_profile(opts.seed, i, opts.profile_names)
            path = tmp / f"{i}.wasm"
            ok, err = smith(opts, i, profile, path, tmp)
            if not ok:
                c["smith_failed"] += 1
                continue
            data = path.read_bytes()
            c["modules"] += 1
            c[f"profile:{profile}"] += 1
            c["bytes"] += len(data)
            funcs, imports, mems, globs, exports = describe(data)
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
                    calls[cid] = (params, results)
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
        out, crashes = run_driver(ROOT / "out/fuzz/smith_diff", plan, tmp, "plain", env)
        for x in crashes:
            found("crash", x["id"], **{k: v for k, v in x.items() if k != "id"})
        if opts.asan:
            env["ASAN_OPTIONS"] = "handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1:detect_stack_use_after_return=0"
            env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
            aout, acrashes = run_driver(ROOT / "out/fuzz/smith_diff_asan", plan, tmp, "asan", env)
            c["sanitized_lines"] += len(aout)
            for x in acrashes:
                found("sanitizer", x["id"], **{k: v for k, v in x.items() if k != "id"})
            if not crashes and not acrashes and aout != out:
                k = next(k for k, (a, b) in enumerate(zip(aout, out)) if a != b)
                found("sanitized_build_differs", out[k].split()[1], plain=out[k][:400], asan=aout[k][:400])

        ours, verdict, loaded = read_driver(out, c, found)

        if opts.node and v8plan:
            text, err = run_v8(opts, v8plan, tmp)
            if err:
                found("harness", indices[0], stderr=err)
            suspects = []
            compare_v8(opts, tmp, text, ours, verdict, loaded, info, c, lambda kind, ident, **d: suspects.append((kind, ident, d)))
            cleared = {}
            for kind, ident, detail in suspects:
                base = ident.split(".")[0]
                if kind != "mutant_verdict":
                    if base not in cleared:
                        cleared[base] = agrees_when_canonical(opts, base, info, tmp)
                    if cleared[base]:
                        c["v8_nan_payload"] += 1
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
    out, crashes = run_driver(ROOT / "out/fuzz/smith_diff", plan, tmp, "canon", dict(os.environ))
    again, bad = collections.Counter(), list(crashes)
    note = lambda kind, ident, **d: bad.append((kind, ident, d))
    ours, verdict, loaded = read_driver(out, again, note)
    text, err = run_v8(opts, [{**info[base]["v8"], "path": str(path)}], tmp)
    compare_v8(opts, tmp, text, ours, verdict, loaded, info, again, note)
    return not bad and not err and again["v8_calls_compared"] > 0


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
        _, results = base["calls"][ident]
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


def build(opts):
    OUT.mkdir(parents=True, exist_ok=True)
    gen = ROOT / "out/jit"
    need = [gen / n for n in ("cw_interp.c", "cw_interp.o", "cw_jit.c", "cw_jit.o", "jit_host.o", "jit_cache.o")]
    if not all(p.exists() for p in need):
        sys.exit("wasm_smith_fuzz: run tools/build_jit_bin.sh first")
    common = ["clang", "-std=c11", "-mcpu=native", f"-I{gen}", "-Ijit", "-Wno-pass-failed", "-Wno-unused-function", "-Wno-unused-label",
              "-Wno-unused-variable", "-Wno-unused-but-set-variable"]
    driver = "tests/fuzz/smith_diff.c"
    subprocess.run([*common, "-O2", "-Wall", "-Wextra", driver, *(str(gen / f"{n}.o") for n in ("cw_interp", "cw_jit", "jit_host", "jit_cache")),
                    "-lz", "-o", str(OUT / "smith_diff")], cwd=ROOT, check=True)
    asan = OUT / "smith_diff_asan"
    sources = [ROOT / driver, gen / "cw_interp.c", gen / "cw_jit.c", ROOT / "jit/jit_host.c", ROOT / "jit/jit_cache.c"]
    if opts.asan and (not asan.exists() or any(s.stat().st_mtime > asan.stat().st_mtime for s in sources)):
        subprocess.run([*common, "-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined", *map(str, sources), "-lz",
                        "-o", str(asan)], cwd=ROOT, check=True)


def campaign(opts):
    version = lambda *cmd: subprocess.run(cmd, capture_output=True, text=True).stdout.strip()
    total, findings, t0 = collections.Counter(), [], time.time()
    batches = [list(range(i, min(i + BATCH, opts.start + opts.count))) for i in range(opts.start, opts.start + opts.count, BATCH)]
    with concurrent.futures.ProcessPoolExecutor(opts.jobs) as pool:
        for k, job in enumerate(concurrent.futures.as_completed([pool.submit(run_batch, opts, b) for b in batches]), 1):
            c, f = job.result()
            total += c
            findings += f
            if k % 50 == 0 or k == len(batches):
                print(f"{total['modules']} modules, {total['calls_compared']} calls, {len(findings)} findings, {time.time() - t0:.0f}s", flush=True)
    findings.sort(key=lambda f: (f["kind"], str(f["id"])))
    summary = {"seed": opts.seed, "start": opts.start, "count": opts.count, "profiles": opts.profile_names,
               "wasm_tools": version(opts.wasm_tools, "--version"),
               "v8": version(opts.node, "-p", "process.versions.v8") if opts.node else None, "sanitizers": opts.asan,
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
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 2))
    ap.add_argument("--seed", default="cleverwasm-1")
    ap.add_argument("--profiles", default=",".join(PROFILES))
    ap.add_argument("--no-asan", dest="asan", action="store_false")
    ap.add_argument("--keep", help="copy every generated module and the driver output here")
    ap.add_argument("--summary", default=str(OUT / "summary.json"))
    ap.add_argument("--continuous", action="store_true", help="repeat with rising indices until ^C or a finding")
    opts = ap.parse_args()
    opts.wasm_tools = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools") or sys.exit("wasm_smith_fuzz: wasm-tools not found")
    opts.node = os.environ.get("NODE") or shutil.which("node")
    opts.profile_names = opts.profiles.split(",")
    if opts.keep:
        os.makedirs(opts.keep, exist_ok=True)
    build(opts)
    while True:
        status = campaign(opts)
        if status or not opts.continuous:
            return status
        opts.start += opts.count


if __name__ == "__main__":
    sys.exit(main())
