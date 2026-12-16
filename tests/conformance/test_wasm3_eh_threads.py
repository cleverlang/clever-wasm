#!/usr/bin/env python3
"""Wasm 3.0 exception handling (try_table / throw / throw_ref / exnref) + threads (0xFE atomics)
conformance for clever-wasm's validator, loader and verified interpreter.

Every case is checked against an expectation AND against independent implementations:

  validation  each module's verdict from `clever_wasm_validate` must equal the expected verdict,
              and so must `wasm-validate --enable-all` (wabt) and V8's `WebAssembly.validate`
              (node --experimental-wasm-exnref) wherever they accept the encoding.
  execution   every call's status/results from the interpreter (tests/conformance/w3_driver.c
              linked against `clever c src/api.clvr --require-noabort`) must equal the expected
              outcome, and V8 must produce the same outcome (same results / same trap class).
              Atomics expectations come from an executable spec model of the threads proposal
              (little-endian memory, natural-alignment then bounds traps, width wrapping,
              sub-word cmpxchg expected-value wrapping) that tracks memory across calls.
              A handful of single-agent semantics V8 cannot express are marked `v8=False`
              (an infinite memory.atomic.wait that would block node forever, and this runtime's
              documented exception-store capacity limit).
  aot         clever_wasm_aot_emit_c must refuse EH / atomics modules (ERR_UNSUPPORTED_RUNTIME)
  jit         with out/jit_test present: every stateless EH/atomics call agrees bit-exactly between
              the ARM64 JIT (+ its per-call interpreter fallback) and the interpreter.

Usage: test_wasm3_eh_threads.py [--clever-bin PATH] [--json OUT] [--no-v8] [--no-jit]
Exit status 0 iff every check passes.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
DEFAULT_CLEVER = "/Users/betterclever/projects/clever/worktrees/cleverlang-031-flow-switch/.lake/build/bin/clever"

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1

TRAPS = {1: "unreachable", 2: "div0", 3: "overflow", 4: "oob", 6: "stack", 12: "uncaught",
         13: "null_exnref", 14: "unaligned", 15: "store_full", 16: "wait_unshared", 17: "deadlock"}


def v8_trap_class(kind, msg):
    m = msg.lower()
    if kind == "Exception":
        return "uncaught"
    for needle, cls in (("unreachable", "unreachable"), ("out of bounds", "oob"), ("unaligned", "unaligned"),
                        ("rethrowing null", "null_exnref"), ("atomics.wait cannot be called", "wait_unshared"),
                        ("call stack", "stack"), ("divide by zero", "div0")):
        if needle in m:
            return cls
    return f"v8:{kind}:{msg}"


# ----------------------------------------------------------------------------------------------
# Binary helpers (signature parsing for the V8 runner, hand-built malformed/invalid modules)
# ----------------------------------------------------------------------------------------------

def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def read_uleb(b, p):
    r = s = 0
    while True:
        x = b[p]
        p += 1
        r |= (x & 0x7F) << s
        s += 7
        if not x & 0x80:
            return r, p


def sec(i, payload):
    return bytes([i]) + uleb(len(payload)) + payload


def vec(items):
    return uleb(len(items)) + b"".join(items)


HDR = b"\x00asm\x01\x00\x00\x00"
VT = {0x7F: "i32", 0x7E: "i64", 0x7D: "f32", 0x7C: "f64", 0x69: "exnref", 0x70: "funcref", 0x6F: "externref"}


def export_sigs(wasm):
    """{export name: (param types, result types)} for function exports."""
    types, funcs, exports, p = [], [], {}, 8
    while p < len(wasm):
        sid = wasm[p]
        size, q = read_uleb(wasm, p + 1)
        end = q + size
        if sid == 1:
            n, q = read_uleb(wasm, q)
            for _ in range(n):
                q += 1
                np_, q = read_uleb(wasm, q)
                ps = [VT[x] for x in wasm[q:q + np_]]
                q += np_
                nr, q = read_uleb(wasm, q)
                rs = [VT[x] for x in wasm[q:q + nr]]
                q += nr
                types.append((ps, rs))
        elif sid == 2:
            n, q = read_uleb(wasm, q)
            for _ in range(n):
                for _ in range(2):
                    ln, q = read_uleb(wasm, q)
                    q += ln
                kind = wasm[q]
                q += 1
                if kind == 0:
                    t, q = read_uleb(wasm, q)
                    funcs.append(t)
                elif kind == 4:
                    q += 1
                    _, q = read_uleb(wasm, q)
                else:
                    raise ValueError("unsupported import kind in test module")
        elif sid == 3:
            n, q = read_uleb(wasm, q)
            for _ in range(n):
                t, q = read_uleb(wasm, q)
                funcs.append(t)
        elif sid == 7:
            n, q = read_uleb(wasm, q)
            for _ in range(n):
                ln, q = read_uleb(wasm, q)
                name = wasm[q:q + ln].decode()
                q += ln
                kind = wasm[q]
                idx, q = read_uleb(wasm, q + 1)
                if kind == 0:
                    exports[name] = types[funcs[idx]]
        p = end
    return exports


# ----------------------------------------------------------------------------------------------
# Tools
# ----------------------------------------------------------------------------------------------

class Tools:
    def __init__(self, args, td):
        self.td = td
        self.n = 0
        self.driver = os.path.join(td, "w3_driver")
        c = os.path.join(td, "interp.c")
        r = subprocess.run([args.clever_bin, "c", os.path.join(REPO, "src/api.clvr"), "--require-noabort", "-o", c],
                           capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f"clever c --require-noabort failed:\n{r.stdout}\n{r.stderr}")
        r = subprocess.run(["clang", "-std=c11", "-O2", "-w", c, os.path.join(HERE, "w3_driver.c"), "-o", self.driver],
                           capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f"clang failed:\n{r.stderr}")
        self.v8 = not args.no_v8
        self.runner = os.path.join(td, "v8_runner.mjs")
        with open(self.runner, "w") as f:
            f.write(V8_RUNNER)

    def wat(self, src, check=True):
        self.n += 1
        w = os.path.join(self.td, f"m{self.n}.wat")
        o = os.path.join(self.td, f"m{self.n}.wasm")
        with open(w, "w") as f:
            f.write(src)
        cmd = ["wat2wasm", "--enable-all", w, "-o", o] + ([] if check else ["--no-check"])
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"wat2wasm: {r.stderr}\n{src}")
        return o

    def raw(self, data):
        self.n += 1
        o = os.path.join(self.td, f"m{self.n}.wasm")
        with open(o, "wb") as f:
            f.write(data)
        return o

    def validate(self, path):
        out = subprocess.run([self.driver, "validate", path], capture_output=True, text=True).stdout
        return int(out.split("=")[1])

    def aot(self, path):
        out = subprocess.run([self.driver, "aot", path], capture_output=True, text=True).stdout
        return int(out.split("=")[1])

    def wabt_valid(self, path):
        return subprocess.run(["wasm-validate", "--enable-all", path], capture_output=True).returncode == 0

    def run(self, path, calls):
        lines = "".join(f"{e} {' '.join(str(a & M64) for a in args)}\n" for e, args in calls)
        r = subprocess.run([self.driver, "batch", path], input=lines, capture_output=True, text=True)
        out = r.stdout.splitlines()
        if out and out[0].startswith("load"):
            return [("load", int(out[0].split("=")[1]))] * len(calls)
        res = []
        for line in out:
            kv = dict(t.split("=", 1) for t in line.split())
            st = int(kv["status"])
            vals = [int(x) for x in kv["res"].split(",") if x]
            res.append(("ok", vals) if st == 0 else ("trap", TRAPS.get(st, f"status{st}")))
        if len(res) != len(calls):
            raise RuntimeError(f"driver produced {len(res)} results for {len(calls)} calls:\n{r.stdout}{r.stderr}")
        return res

    def run_v8(self, path, calls):
        """Sequential calls on ONE V8 instance; None entries are skipped (v8=False)."""
        sigs = export_sigs(open(path, "rb").read())
        spec = {"wasm": path, "calls": [None if c is None else
                                        {"e": c[0], "args": [str(a) for a in c[1]],
                                         "pt": sigs[c[0]][0], "rt": sigs[c[0]][1]} for c in calls]}
        sp = path + ".json"
        with open(sp, "w") as f:
            json.dump(spec, f)
        r = subprocess.run(["node", "--experimental-wasm-exnref", self.runner, sp], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"v8 runner failed: {r.stderr}")
        out = []
        for line in r.stdout.splitlines():
            d = json.loads(line)
            if d is None:
                out.append(None)
            elif "ok" in d:
                out.append(("ok", [int(x) for x in d["ok"]]))
            else:
                out.append(("trap", v8_trap_class(d["kind"], d["msg"])))
        return out, sigs

    def v8_valid(self, path):
        spec = {"validate": path}
        sp = path + ".v.json"
        with open(sp, "w") as f:
            json.dump(spec, f)
        r = subprocess.run(["node", "--experimental-wasm-exnref", self.runner, sp], capture_output=True, text=True)
        return r.stdout.strip() == "true"


V8_RUNNER = r"""
import fs from 'fs';
const spec = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
if (spec.validate) {
  console.log(WebAssembly.validate(fs.readFileSync(spec.validate)));
  process.exit(0);
}
const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(spec.wasm)), {});
const M64 = (1n << 64n) - 1n;
const toJs = (t, s) => {
  const v = BigInt(s);
  if (t === 'i32') return Number(BigInt.asIntN(32, v));
  if (t === 'i64') return BigInt.asIntN(64, v);
  if (t === 'f32') { const b = new DataView(new ArrayBuffer(4)); b.setUint32(0, Number(v & 0xFFFFFFFFn)); return b.getFloat32(0); }
  if (t === 'f64') { const b = new DataView(new ArrayBuffer(8)); b.setBigUint64(0, v & M64); return b.getFloat64(0); }
  throw new Error('param type ' + t);
};
const fromJs = (t, x) => {
  if (t === 'i32') return (BigInt(x) & 0xFFFFFFFFn).toString();
  if (t === 'i64') return (BigInt(x) & M64).toString();
  if (t === 'f32') { const b = new DataView(new ArrayBuffer(4)); b.setFloat32(0, x); return BigInt(b.getUint32(0)).toString(); }
  if (t === 'f64') { const b = new DataView(new ArrayBuffer(8)); b.setFloat64(0, x); return b.getBigUint64(0).toString(); }
  throw new Error('result type ' + t);
};
for (const c of spec.calls) {
  if (c === null) { console.log('null'); continue; }
  try {
    const r = inst.exports[c.e](...c.args.map((a, i) => toJs(c.pt[i], a)));
    const rs = c.rt.length === 0 ? [] : c.rt.length === 1 ? [r] : r;
    console.log(JSON.stringify({ ok: rs.map((x, i) => fromJs(c.rt[i], x)) }));
  } catch (e) {
    const kind = e instanceof WebAssembly.Exception ? 'Exception' : e.constructor.name;
    console.log(JSON.stringify({ kind, msg: String(e.message) }));
  }
}
"""


# ----------------------------------------------------------------------------------------------
# Results bookkeeping
# ----------------------------------------------------------------------------------------------

class Report:
    def __init__(self):
        self.suites = {}
        self.failures = []
        self.notes = {}

    def check(self, suite, name, ok, detail=""):
        s = self.suites.setdefault(suite, {"checks": 0, "pass": 0})
        s["checks"] += 1
        if ok:
            s["pass"] += 1
        else:
            self.failures.append(f"[{suite}] {name}: {detail}")


def norm(outcome, rtypes):
    """Mask result words by their declared types (the interpreter keeps i32 zero-extended)."""
    if outcome[0] != "ok":
        return outcome
    return ("ok", [v & (M32 if t in ("i32", "f32") else M64) for v, t in zip(outcome[1], rtypes)])


def run_exec_suite(tools, rep, suite, path, cases):
    """cases: list of (export, args, expected, v8_enabled). expected: ('ok', [vals]) | ('trap', cls)."""
    calls = [(e, a) for e, a, _, _ in cases]
    ours = tools.run(path, calls)
    sigs = export_sigs(open(path, "rb").read())
    v8 = None
    if tools.v8:
        v8, _ = tools.run_v8(path, [(e, a) if use else None for e, a, _, use in cases])
    for i, (e, a, exp, use) in enumerate(cases):
        rt = sigs[e][1]
        o = norm(ours[i], rt)
        x = norm(exp, rt)
        name = f"{os.path.basename(path)}:{e}({', '.join(hex(v) for v in a)})"
        rep.check(suite, name, o == x, f"interpreter {o} != expected {x}")
        if v8 is not None and use:
            w = norm(v8[i], rt)
            rep.check(suite + "-v8", name, w == x, f"V8 {w} != expected {x}")


# ----------------------------------------------------------------------------------------------
# Exception handling execution cases
# ----------------------------------------------------------------------------------------------

EH_CORE = r"""
(module
  (type $ii_i (func (param i32 i32) (result i32)))
  (tag $e0)
  (tag $e1 (param i32))
  (tag $e2 (param i64 i32 f64))
  (tag $e3 (param i32))
  (tag $ex (param exnref))
  (global $saved (mut exnref) (ref.null exn))
  (global $count (mut i32) (i32.const 0))

  (func $throw1 (param i32) (throw $e1 (local.get 0)))
  (func $throw3 (param i32) (throw $e3 (local.get 0)))
  (func $throw1_i (param i32) (result i32) (throw $e1 (local.get 0)))
  (func $deep (param i32 i32)
    (if (i32.eqz (local.get 0)) (then (call $throw1 (local.get 1))))
    (call $deep (i32.sub (local.get 0) (i32.const 1)) (local.get 1)))

  (func (export "same_frame") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (throw $e1 (local.get 0)))
      (i32.const -1)))

  (func (export "deep") (param i32 i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (call $deep (local.get 0) (local.get 1)))
      (i32.const -1)))

  (func $thr2 (param i64 i32 f64) (throw $e2 (local.get 0) (local.get 1) (local.get 2)))
  (func (export "multi") (param i64 i32 f64) (result i64 i32 f64)
    (block $h (result i64 i32 f64)
      (try_table (catch $e2 $h) (call $thr2 (local.get 0) (local.get 1) (local.get 2)))
      (i64.const 0) (i32.const 0) (f64.const 0)))

  (func $inner (param i32 i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e3 $h)
        (if (local.get 0) (then (call $throw3 (local.get 1))) (else (call $throw1 (local.get 1)))))
      (i32.const -1))
    (i32.const 1000) (i32.add))
  (func (export "outer") (param i32 i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (return (call $inner (local.get 0) (local.get 1))))
      (i32.const -1))
    (i32.const 2000) (i32.add))

  (func (export "outer_all") (param i32) (result i32)
    (block $h
      (try_table (catch_all $h) (drop (call $inner (i32.const 0) (local.get 0))))
      (return (i32.const -1)))
    (i32.const 77))

  (func (export "rethrow") (param i32) (result i32)
    (local $x exnref)
    (block $h (result i32)
      (try_table (catch $e1 $h)
        (block $r (result i32 exnref)
          (try_table (catch_ref $e1 $r) (call $throw1 (local.get 0)))
          (unreachable))
        (local.set $x)
        (if (i32.ne (local.get 0)) (then (unreachable)))
        (throw_ref (local.get $x)))
      (i32.const -1)))

  (func $rethrow_all (param i32)
    (block $r (result exnref)
      (try_table (catch_all_ref $r) (call $throw1 (local.get 0)))
      (return))
    (throw_ref))
  (func (export "rethrow_all") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (call $rethrow_all (local.get 0)))
      (i32.const -1)))

  (func (export "uncaught") (param i32) (call $throw1 (local.get 0)))
  (func (export "uncaught_e0") (throw $e0))
  (func (export "null_rethrow") (throw_ref (ref.null exn)))
  (func (export "null_global_rethrow") (throw_ref (global.get $saved)))

  (func (export "region_exit") (param i32) (result i32)
    (block $h (result i32)
      (block $out
        (try_table (catch $e1 $h) (br $out)))
      (call $throw1 (local.get 0))
      (i32.const -1)))
  (func (export "region_exit_wrapped") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (return (i32.add (call $region_exit_inner (local.get 0)) (i32.const 1))))
      (i32.const -1))
    (i32.const 500) (i32.add))
  (func $region_exit_inner (param i32) (result i32)
    (block $h (result i32)
      (block $out
        (try_table (catch $e1 $h) (br $out)))
      (call $throw1 (local.get 0))
      (i32.const -1)))

  (func (export "params") (param i32 i32) (result i32)
    (block $h (result i32)
      (local.get 0) (local.get 1)
      ;; inline params: wat2wasm 1.0.42 encodes `try_table (type $t)` as blocktype 0x40 (a wabt bug)
      (try_table (param i32 i32) (result i32) (catch $e1 $h)
        (i32.add) (call $throw1) (i32.const 0))))

  (func (export "retry") (param i32) (result i32)
    (local $n i32)
    (loop $again
      (try_table (catch_all $again)
        (local.set $n (i32.add (local.get $n) (i32.const 1)))
        (if (i32.lt_u (local.get $n) (local.get 0)) (then (call $throw1 (local.get $n))))))
    (local.get $n))

  (func (export "stack_discard") (param i32) (result i32)
    (i32.const 100)
    (block $h (result i32)
      (i32.const 1) (i32.const 2) (i32.const 3)
      (try_table (catch $e1 $h)
        (i32.const 9) (i32.const 8) (call $throw1 (local.get 0)) (drop) (drop))
      (drop) (drop) (drop) (i32.const -1))
    (i32.add))

  (func $rec (param i32 i32) (result i32)
    (local $x exnref)
    (if (i32.eqz (local.get 0)) (then (call $throw1 (local.get 1))))
    (block $r (result i32 exnref)
      (try_table (catch_ref $e1 $r) (return (call $rec (i32.sub (local.get 0) (i32.const 1)) (local.get 1))))
      (unreachable))
    (local.set $x)
    (drop)
    (global.set $count (i32.add (global.get $count) (i32.const 1)))
    (throw_ref (local.get $x)))
  (func (export "rec") (param i32 i32) (result i32)
    (global.set $count (i32.const 0))
    (block $h (result i32)
      (try_table (catch $e1 $h) (drop (call $rec (local.get 0) (local.get 1))))
      (i32.const -1))
    (i32.add (i32.shl (global.get $count) (i32.const 16))))

  (func $tail_escape (export "tail_escape") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (return_call $throw1_i (local.get 0)))
      (i32.const -1)))
  (func (export "tail_escape_caught") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e1 $h) (return (call $tail_escape (local.get 0))))
      (i32.const -1))
    (i32.const 3000) (i32.add))

  (func $rethrow_ref (param exnref) (throw_ref (local.get 0)))
  (func (export "pass_ref") (param i32) (result i32)
    (local $x exnref)
    (block $h (result i32)
      (try_table (catch $e1 $h)
        (block $r (result i32 exnref)
          (try_table (catch_ref $e1 $r) (call $throw1 (local.get 0)))
          (unreachable))
        (local.set $x)
        (drop)
        (call $rethrow_ref (local.get $x)))
      (i32.const -1)))

  (func (export "gc_stress") (param i32) (result i32)
    (local $i i32)
    (loop $l
      (block $r (result i32 exnref)
        (try_table (catch_ref $e1 $r) (call $throw1 (local.get $i)))
        (unreachable))
      (global.set $saved)
      (drop)
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (block $h (result i32)
      (try_table (catch $e1 $h) (throw_ref (global.get $saved)))
      (i32.const -1)))

  (func (export "wrap") (param i32) (result i32)
    (local $x exnref)
    (block $outer (result i32)
      (try_table (catch $e1 $outer)
        (block $w (result exnref)
          (try_table (catch $ex $w)
            (block $r (result i32 exnref)
              (try_table (catch_ref $e1 $r) (call $throw1 (local.get 0)))
              (unreachable))
            (local.set $x)
            (drop)
            (throw $ex (local.get $x)))
          (unreachable))
        (throw_ref))
      (i32.const -1)))

  (func (export "trap_in_try") (result i32)
    (block $h
      (try_table (catch_all $h) (unreachable)))
    (i32.const 5))

  (func (export "isnull") (result i32) (local exnref) (ref.is_null (local.get 0)))
  (func (export "isnull_caught") (result i32)
    (block $r (result exnref)
      (try_table (catch_all_ref $r) (throw $e0))
      (unreachable))
    (ref.is_null))

  (func (export "no_throw") (param i32) (result i32)
    (block $h (result i32)
      (try_table (result i32) (catch $e1 $h) (i32.add (local.get 0) (i32.const 1)))))

  (func (export "clause_order") (param i32) (result i32)
    (block $a (result i32)
      (block $b (result i32)
        (try_table (catch $e1 $a) (catch $e1 $b) (call $throw1 (local.get 0)))
        (i32.const -1))
      (i32.const 100) (i32.add)))

  (func (export "e0") (result i32)
    (block $h
      (try_table (catch $e0 $h) (throw $e0))
      (return (i32.const -1)))
    (i32.const 42))

  (func (export "func_label") (param i32) (result i32)
    (try_table (catch $e1 0) (call $throw1 (local.get 0)))
    (i32.const -1))

  (func (export "distinct_tags") (param i32) (result i32)
    (block $h1 (result i32)
      (block $h3 (result i32)
        (try_table (catch $e3 $h3) (catch $e1 $h1) (call $throw1 (local.get 0)))
        (i32.const -1))
      (i32.const 1) (i32.add)))

  ;; both nested try_tables catch $e1: the innermost one must win
  (func (export "nest_innermost") (param i32) (result i32)
    (block $o (result i32)
      (try_table (catch $e1 $o)
        (block $i (result i32)
          (try_table (catch $e1 $i) (call $throw1 (local.get 0)))
          (i32.const -1))
        (i32.const 1000) (i32.add) (return))
      (i32.const -1))
    (i32.const 2000) (i32.add))
  (func (export "nest_innermost_cross_frame") (param i32) (result i32)
    (block $o (result i32)
      (try_table (catch $e1 $o) (return (i32.add (call $inner_all (local.get 0)) (i32.const 1000))))
      (i32.const -1))
    (i32.const 2000) (i32.add))
  (func $inner_all (param i32) (result i32)
    (block $i (result i32)
      (try_table (catch $e1 $i) (call $throw1 (local.get 0)))
      (i32.const -1)))

  ;; a saved exnref stays valid after the same exception is caught by a non-ref catch, and
  ;; other throws in between must not reuse its slot
  (func (export "reuse_ref") (param i32) (result i32)
    (local $a i32) (local $b i32)
    (block $r (result i32 exnref)
      (try_table (catch_ref $e1 $r) (call $throw1 (local.get 0)))
      (unreachable))
    (global.set $saved) (drop)
    (block $h (result i32) (try_table (catch $e1 $h) (throw_ref (global.get $saved))) (i32.const -1))
    (local.set $a)
    (block $h (result i32) (try_table (catch $e1 $h) (call $throw1 (i32.const 7))) (i32.const -1))
    (local.set $b)
    (block $h (result i32) (try_table (catch $e1 $h) (throw_ref (global.get $saved))) (i32.const -1))
    (i32.add (local.get $a))
    (i32.add (i32.mul (local.get $b) (i32.const 1000))))

  (func (export "handler_throws") (param i32) (result i32)
    (block $h2 (result i32)
      (try_table (catch $e3 $h2)
        (block $h1 (result i32)
          (try_table (catch $e1 $h1) (call $throw1 (local.get 0)))
          (i32.const -1))
        (call $throw3 (i32.mul (i32.const 2))))
      (i32.const -1)))
)
"""

JIT_ROOT_TMPL = r"""(module
  (tag $e (param i32))
  (func $helper (param i32) (result i32)
    (block $h %s
      (try_table (%s) (throw $e (local.get 0)))
      (unreachable))
    %s)
  (func (export "native_loop") (param i32) (result i32)
    (local $i i32) (local $acc i32)
    (block $done
      (loop $l
        (br_if $done (i32.ge_u (local.get $i) (local.get 0)))
        (local.set $acc (i32.add (local.get $acc) (call $helper (local.get $i))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $l)))
    (local.get $acc))
  (func (export "one") (param i32) (result i32) (call $helper (local.get 0))))
"""

EH_NOREF = r"""
(module
  (tag $e (param i32))
  (func $t (param i32) (throw $e (local.get 0)))
  (func (export "loop") (param i32) (result i32)
    (local $i i32) (local $acc i32)
    (loop $l
      (block $h (result i32)
        (try_table (catch $e $h) (call $t (local.get $i)))
        (i32.const 0))
      (local.set $acc (i32.add (local.get $acc)))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (local.get $acc))
  (func (export "uncaught") (param i32) (call $t (local.get 0)))
)
"""

EH_STORE = r"""
(module
  (tag $e (param i32))
  (func $hold (export "hold") (param i32) (result i32)
    (local exnref)
    (if (i32.eqz (local.get 0)) (then (return (i32.const 0))))
    (block $r (result exnref)
      (try_table (catch_all_ref $r) (throw $e (local.get 0)))
      (unreachable))
    (local.set 1)
    (i32.add (call $hold (i32.sub (local.get 0) (i32.const 1))) (i32.const 1)))
)
"""


def eh_cases():
    ok = lambda *v: ("ok", list(v))
    trap = lambda c: ("trap", c)
    f64 = lambda x: struct.unpack("<Q", struct.pack("<d", x))[0]
    core = [
        ("same_frame", [7], ok(7)), ("same_frame", [M32], ok(M32)),
        ("deep", [0, 5], ok(5)), ("deep", [1, 6], ok(6)), ("deep", [50, 123456], ok(123456)),
        ("deep", [300, 99], ok(99)),
        ("multi", [0x8000000000000001, 0xDEADBEEF, f64(-2.5)], ok(0x8000000000000001, 0xDEADBEEF, f64(-2.5))),
        ("outer", [1, 5], ok(1005)), ("outer", [0, 5], ok(2005)),
        ("outer_all", [9], ok(77)),
        ("rethrow", [31], ok(31)), ("rethrow_all", [32], ok(32)),
        ("uncaught", [1], trap("uncaught")), ("uncaught_e0", [], trap("uncaught")),
        ("null_rethrow", [], trap("null_exnref")), ("null_global_rethrow", [], trap("null_exnref")),
        ("region_exit", [4], trap("uncaught")), ("region_exit_wrapped", [4], ok(504)),
        ("params", [40, 2], ok(42)), ("retry", [1], ok(1)), ("retry", [9], ok(9)),
        ("stack_discard", [11], ok(111)), ("rec", [10, 7], ok(7 + (10 << 16))), ("rec", [0, 3], ok(3)),
        ("tail_escape", [6], trap("uncaught")), ("tail_escape_caught", [6], ok(3006)),
        ("pass_ref", [8], ok(8)), ("gc_stress", [1000], ok(999)), ("gc_stress", [3], ok(2)),
        ("wrap", [12], ok(12)), ("trap_in_try", [], trap("unreachable")),
        ("isnull", [], ok(1)), ("isnull_caught", [], ok(0)),
        ("no_throw", [41], ok(42)), ("clause_order", [5], ok(5)), ("e0", [], ok(42)),
        ("func_label", [77], ok(77)), ("distinct_tags", [3], ok(3)), ("handler_throws", [21], ok(42)),
        ("nest_innermost", [5], ok(1005)), ("nest_innermost_cross_frame", [6], ok(1006)),
        ("reuse_ref", [11], ok(11 + 11 + 7000)),
        # state is consistent after every kind of unwind: re-run earlier cases at the end
        ("deep", [20, 1], ok(1)), ("gc_stress", [600], ok(599)), ("rethrow", [M32], ok(M32)),
    ]
    noref = [("uncaught", [i], trap("uncaught")) for i in range(300)] + [
        ("loop", [10000], ok(sum(range(10000)))), ("loop", [1], ok(0))]
    store = [
        ("hold", [200], ok(200), True),
        # 300 simultaneously live exnrefs exceed this runtime's 256-slot exception store
        # (documented capacity limit, like the value/call stack capacities): V8 has no such limit.
        ("hold", [300], trap("store_full"), False),
        # every slot held by the trapped run is garbage now: the collector reclaims them
        ("hold", [255], ok(255), True), ("hold", [256], ok(256), True),
    ]
    return ([(e, a, x, True) for e, a, x in core], [(e, a, x, True) for e, a, x in noref], store)


# ----------------------------------------------------------------------------------------------
# Atomics: generated module + executable spec model
# ----------------------------------------------------------------------------------------------

SLOTS = [("i32", 2, ""), ("i64", 3, ""), ("i32", 0, "8"), ("i32", 1, "16"), ("i64", 0, "8"), ("i64", 1, "16"),
         ("i64", 2, "32")]
RMW = ["add", "sub", "and", "or", "xor", "xchg"]


def atomic_ops():
    """[(export, wat instr name, group, valtype, log2w)] for every memory-access atomic."""
    ops = []
    for k, (t, lw, sfx) in enumerate(SLOTS):
        ops.append((f"load_{k}", f"{t}.atomic.load{sfx}" + ("_u" if sfx else ""), "load", t, lw))
        ops.append((f"store_{k}", f"{t}.atomic.store{sfx}", "store", t, lw))
        for g in RMW + ["cmpxchg"]:
            name = f"{t}.atomic.rmw{sfx}.{g}" + ("_u" if sfx else "")
            ops.append((f"{g}_{k}", name, g, t, lw))
    return ops


def atomics_wat(shared=True, offset=0):
    fs = []
    off = f" offset={offset}" if offset else ""
    for ex, name, g, t, lw in atomic_ops():
        if g == "load":
            fs.append(f'(func (export "{ex}") (param i32) (result {t}) ({name}{off} (local.get 0)))')
        elif g == "store":
            fs.append(f'(func (export "{ex}") (param i32 {t}) ({name}{off} (local.get 0) (local.get 1)))')
        elif g == "cmpxchg":
            fs.append(f'(func (export "{ex}") (param i32 {t} {t}) (result {t}) '
                      f'({name}{off} (local.get 0) (local.get 1) (local.get 2)))')
        else:
            fs.append(f'(func (export "{ex}") (param i32 {t}) (result {t}) ({name}{off} (local.get 0) (local.get 1)))')
    fs.append(f'(func (export "notify") (param i32 i32) (result i32) (memory.atomic.notify{off} (local.get 0) (local.get 1)))')
    fs.append(f'(func (export "wait32") (param i32 i32 i64) (result i32) '
              f'(memory.atomic.wait32{off} (local.get 0) (local.get 1) (local.get 2)))')
    fs.append(f'(func (export "wait64") (param i32 i64 i64) (result i32) '
              f'(memory.atomic.wait64{off} (local.get 0) (local.get 1) (local.get 2)))')
    fs.append('(func (export "fence") (result i32) (atomic.fence) (i32.const 1))')
    fs.append('(func (export "peek") (param i32) (result i64) (i64.load (local.get 0)))')
    fs.append('(func (export "poke") (param i32 i64) (i64.store (local.get 0) (local.get 1)))')
    mem = "(memory 1 1 shared)" if shared else "(memory 1 1)"
    return "(module " + mem + "\n  " + "\n  ".join(fs) + ")"


class AtomicModel:
    """Executable threads-proposal semantics for one single-agent memory of 1 page."""

    def __init__(self, shared, offset):
        self.mem = bytearray(65536)
        self.shared = shared
        self.off = offset
        self.ops = {e: (g, t, lw) for e, _, g, t, lw in atomic_ops()}

    def _ld(self, ea, w):
        return int.from_bytes(self.mem[ea:ea + w], "little")

    def _st(self, ea, w, v):
        self.mem[ea:ea + w] = (v & ((1 << (8 * w)) - 1)).to_bytes(w, "little")

    def _check(self, addr, lw, plain=False):
        ea = (addr & M32) + (0 if plain else self.off)
        w = 1 << lw
        if not plain and ea % w:
            return None, "unaligned"
        if ea + w > len(self.mem):
            return None, "oob"
        return ea, None

    def call(self, ex, args):
        if ex == "fence":
            return ("ok", [1])
        if ex == "peek":
            ea, tr = self._check(args[0], 3, plain=True)
            return ("trap", tr) if tr else ("ok", [self._ld(ea, 8)])
        if ex == "poke":
            ea, tr = self._check(args[0], 3, plain=True)
            if tr:
                return ("trap", tr)
            self._st(ea, 8, args[1])
            return ("ok", [])
        if ex in ("notify", "wait32", "wait64"):
            lw = 3 if ex == "wait64" else 2
            ea, tr = self._check(args[0], lw)
            if tr:
                return ("trap", tr)
            if ex == "notify":
                return ("ok", [0])
            if not self.shared:
                return ("trap", "wait_unshared")
            m = M64 if lw == 3 else M32
            if self._ld(ea, 1 << lw) != args[1] & m:
                return ("ok", [1])
            return ("ok", [2]) if args[2] & (1 << 63) == 0 else ("trap", "deadlock")
        g, t, lw = self.ops[ex]
        ea, tr = self._check(args[0], lw)
        if tr:
            return ("trap", tr)
        w = 1 << lw
        m = (1 << (8 * w)) - 1
        old = self._ld(ea, w)
        if g == "load":
            return ("ok", [old])
        if g == "store":
            self._st(ea, w, args[1])
            return ("ok", [])
        if g == "cmpxchg":
            if old == args[1] & m:
                self._st(ea, w, args[2])
            return ("ok", [old])
        v = args[1]
        new = {"add": old + v, "sub": old - v, "and": old & v, "or": old | v, "xor": old ^ v, "xchg": v}[g]
        self._st(ea, w, new)
        return ("ok", [old])


def atomics_calls(model, sigs):
    """A long stateful call sequence covering every op x width x edge operand, alignment and
    bounds traps; expectations computed by the model as it goes."""
    olds = [M64, 0x8000000000000000, 0x0123456789ABCDEF, 0]
    vals = [1, M64, 0xFEDCBA9876543210, 0x00000000000000FF]
    seq = []
    base = 64
    for ex, _, g, t, lw in atomic_ops():
        w = 1 << lw
        tm = M32 if t == "i32" else M64
        for old, v in zip(olds, vals):
            seq.append(("poke", [base, old]))
            if g == "load":
                seq.append((ex, [base + 8 - w]))  # last aligned slot of the 8-byte word
                seq.append((ex, [base]))
            elif g == "store":
                seq.append((ex, [base, v & tm]))
            elif g == "cmpxchg":
                seq.append((ex, [base, old & tm, v & tm]))              # succeeds (old matches)
                seq.append((ex, [base, (old ^ 1) & tm, v & tm]))        # fails
                seq.append((ex, [base, ((old & ((1 << (8 * w)) - 1)) | (0xA5 << (8 * w) if w < 8 else 0)) & tm,
                                 old & tm]))                            # expected wrapped to width
            else:
                seq.append((ex, [base, v & tm]))
            seq.append(("peek", [base]))
        args_tail = {"load": [], "store": [0], "cmpxchg": [0, 0]}.get(g, [0])
        if w > 1:
            seq.append((ex, [base + 1] + args_tail))          # misaligned
            seq.append((ex, [base + w // 2] + args_tail))     # misaligned by half
        seq.append((ex, [65536 - w] + args_tail))             # last in-bounds aligned address
        seq.append((ex, [65536] + args_tail))                 # out of bounds, aligned
        seq.append((ex, [M32 - w + 1] + args_tail))           # wraps in u32, aligned: OOB
        if w > 1:
            seq.append((ex, [65535] + args_tail))             # unaligned AND out of bounds
    for addr in (base, base + 1, base + 2, 65532, 65536):
        seq.append(("notify", [addr, 3]))
    seq.append(("poke", [base, 0x1111111122222222]))
    for ex, exp in (("wait32", 0x22222222), ("wait64", 0x1111111122222222)):
        seq.append((ex, [base, exp, 0]))          # equal, timeout 0 -> 2 (timed-out)
        seq.append((ex, [base, exp, 1000]))       # equal, finite timeout -> 2
        seq.append((ex, [base, exp ^ 1, 0]))      # not equal -> 1
        seq.append((ex, [base, exp ^ 1, M64]))    # not equal, infinite timeout -> 1
        seq.append((ex, [base + 2, exp, 0]))      # unaligned
        seq.append((ex, [65536, exp, 0]))         # out of bounds
    seq.append(("fence", []))
    out = []
    for ex, args in seq:
        out.append((ex, args, model.call(ex, args), True))
    return out


def deadlock_calls(model):
    # An infinite wait on an equal value can never be woken in a single-agent store: this runtime
    # traps instead of hanging (V8 would block node's main thread forever, so it is not asked).
    model.call("poke", [64, 5])
    return [("poke", [64, 5], ("ok", []), True), ("wait32", [64, 5, M64], ("trap", "deadlock"), False),
            ("wait64", [64, 5, M64], ("trap", "deadlock"), False)]


# ----------------------------------------------------------------------------------------------
# Validation corpus
# ----------------------------------------------------------------------------------------------

def tagsec(entries):
    return sec(13, vec([b"\x00" + uleb(t) for t in entries]))


def typesec(sigs):
    return sec(1, vec([b"\x60" + vec([bytes([p]) for p in ps]) + vec([bytes([r]) for r in rs]) for ps, rs in sigs]))


def func_module(body, sig=((), ()), extra_types=(), tags=(), mem=None, pre=b""):
    """One function of type 0 = sig, extra types after it, optional tags (type indices)."""
    m = HDR + typesec([sig] + list(extra_types)) + sec(3, vec([uleb(0)]))
    if mem is not None:
        m += sec(5, vec([mem]))
    if tags:
        m += tagsec(tags)
    m += pre
    m += sec(10, vec([vec_body(body)]))
    return m


def vec_body(code):
    b = b"\x00" + code + b"\x0b"
    return uleb(len(b)) + b


def validation_cases(tools):
    """[(name, path, expect_valid, oracle_flags)] ; oracle_flags: which oracles can encode it."""
    W = lambda src, check=True: tools.wat(src, check)
    cases = []
    add = lambda n, p, v: cases.append((n, p, v))
    E = "(tag $e (param i32))"
    # ---- valid ----
    add("eh_core", tools.wat(EH_CORE), True)
    add("atomics_shared", tools.wat(atomics_wat(True)), True)
    add("atomics_unshared", tools.wat(atomics_wat(False)), True)
    add("tag_import_export", W('(module (import "m" "t" (tag $t (param i64))) (tag $u) '
                               '(export "t" (tag $t)) (export "u" (tag $u)))'), True)
    add("exnref_everywhere", W('(module (global (mut exnref) (ref.null exn)) '
                               '(func (param exnref) (result exnref) (local exnref) (local.get 0)) '
                               '(tag (param exnref)))'), True)
    add("catch_to_func_label", W(f'(module {E} (func (result i32) (try_table (catch $e 0) '
                                 '(throw $e (i32.const 1))) (i32.const 0)))'), True)
    add("catch_all_ref_block", W('(module (func (block $r (result exnref) (try_table (catch_all_ref $r)) '
                                 '(return)) (drop)))'), True)
    add("throw_in_unreachable", W(f'(module {E} (func (result i32) (unreachable) (throw $e) (i32.add)))'), True)
    add("try_table_unreachable", W(f'(module {E} (func (unreachable) (try_table (result i64) (unreachable)) '
                                   '(drop)))'), True)
    add("catch_to_loop_params", W(f'(module {E} (func (i32.const 0) (loop $l (param i32) (drop) '
                                  '(try_table (catch $e $l) (throw $e (i32.const 1))))))'), True)
    add("catch_to_loop_wrong", W(f'(module {E} (func (i64.const 0) (loop $l (param i64) (drop) '
                                 '(try_table (catch $e $l) (throw $e (i32.const 1))))))', False), False)
    add("shared_mem_flag3", HDR_raw(tools, sec(5, vec([b"\x03\x01\x02"]))), True)
    add("fence_only_no_mem", W('(module (func (atomic.fence)))'), True)
    add("nested_try_tables", W(f'(module {E} (func (result i32) (block $a (result i32) (try_table (catch $e $a) '
                               '(block $b (result i32) (try_table (result i32) (catch $e $b) (i32.const 1))) '
                               '(drop) (throw $e (i32.const 2))) (unreachable))))'), True)
    # ---- invalid (type errors: encodable by wat2wasm --no-check) ----
    add("throw_wrong_type", W(f'(module {E} (func (throw $e (i64.const 1))))', False), False)
    add("throw_missing_operand", W(f'(module {E} (func (throw $e)))', False), False)
    add("catch_label_mismatch", W(f'(module {E} (func (block $h (result i64) '
                                  '(try_table (catch $e $h)) (i64.const 0)) (drop)))', False), False)
    add("catch_ref_needs_exnref", W(f'(module {E} (func (block $h (result i32) '
                                    '(try_table (catch_ref $e $h)) (i32.const 0)) (drop)))', False), False)
    add("catch_all_label_values", W('(module (func (block $h (result i32) (try_table (catch_all $h)) '
                                    '(i32.const 0)) (drop)))', False), False)
    add("catch_all_ref_empty_label", W('(module (func (block $h (try_table (catch_all_ref $h)))))', False), False)
    add("throw_ref_i32", W('(module (func (throw_ref (i32.const 0))))', False), False)
    add("throw_ref_funcref", W('(module (func (throw_ref (ref.null func))))', False), False)
    add("try_table_result_mismatch", W('(module (func (result i32) (try_table (result i32) (i64.const 0))))',
                                       False), False)
    add("atomic_load_align2", W('(module (memory 1 1 shared) (func (result i32) '
                                '(i32.atomic.load align=2 (i32.const 0))))', False), False)
    add("atomic_rmw64_align4", W('(module (memory 1 1 shared) (func (result i64) '
                                 '(i64.atomic.rmw.add align=4 (i32.const 0) (i64.const 1))))', False), False)
    add("atomic_load8_align2", W('(module (memory 1 1 shared) (func (result i32) '
                                 '(i32.atomic.load8_u align=2 (i32.const 0))))', False), False)
    add("atomic_cmpxchg16_align1", W('(module (memory 1 1 shared) (func (result i64) '
                                     '(i64.atomic.rmw16.cmpxchg_u align=1 (i32.const 0) (i64.const 0) '
                                     '(i64.const 1))))', False), False)
    add("atomic_no_memory", W('(module (func (result i32) (i32.atomic.load (i32.const 0))))', False), False)
    add("wait32_wrong_types", W('(module (memory 1 1 shared) (func (result i32) (memory.atomic.wait32 '
                                '(i32.const 0) (i64.const 0) (i64.const 0))))', False), False)
    add("cmpxchg_wrong_types", W('(module (memory 1 1 shared) (func (result i32) (i32.atomic.rmw.cmpxchg '
                                 '(i32.const 0) (i64.const 0) (i32.const 0))))', False), False)
    add("rmw_i64_operand_on_i32", W('(module (memory 1 1 shared) (func (result i32) (i32.atomic.rmw.add '
                                    '(i32.const 0) (i64.const 0))))', False), False)
    # ---- invalid / malformed (hand-built binaries) ----
    i32 = 0x7F
    add("tag_type_has_results", tools.raw(HDR + typesec([((i32,), (i32,))]) + tagsec([0])), False)
    add("tag_type_oob", tools.raw(HDR + typesec([((), ())]) + tagsec([1])), False)
    add("tag_bad_attribute", tools.raw(HDR + typesec([((), ())]) + sec(13, vec([b"\x01\x00"]))), False)
    add("throw_tag_oob", tools.raw(func_module(b"\x08\x00")), False)
    add("export_tag_oob", tools.raw(HDR + typesec([((), ())]) + tagsec([0]) +
                                    sec(7, vec([uleb(1) + b"t" + b"\x04" + uleb(1)]))), False)
    add("tag_after_global", tools.raw(HDR + typesec([((), ())]) +
                                      sec(6, vec([b"\x7f\x00\x41\x00\x0b"])) + tagsec([0])), False)
    add("tag_before_memory", tools.raw(HDR + typesec([((), ())]) + tagsec([0]) +
                                       sec(5, vec([b"\x00\x01"]))), False)
    add("tag_section_ok_order", tools.raw(HDR + typesec([((), ())]) + sec(5, vec([b"\x00\x01"])) + tagsec([0]) +
                                          sec(6, vec([b"\x7f\x00\x41\x00\x0b"]))), True)
    add("catch_kind_4", tools.raw(func_module(b"\x1f\x40\x01\x04\x00\x0b", tags=[0])), False)
    add("catch_label_oob", tools.raw(func_module(b"\x1f\x40\x01\x02\x01\x0b", tags=[0])), False)
    add("catch_tag_oob", tools.raw(func_module(b"\x1f\x40\x01\x00\x01\x00\x0b", tags=[0])), False)
    add("catch_all_func_label", tools.raw(func_module(b"\x1f\x40\x01\x02\x00\x0b", tags=[0])), True)
    add("shared_mem_no_max", HDR_raw(tools, sec(5, vec([b"\x02\x01"]))), False)
    add("shared_table", tools.raw(HDR + sec(4, vec([b"\x70\x03\x01\x02"]))), False)
    add("fence_bad_reserved", tools.raw(func_module(b"\xfe\x03\x01", mem=b"\x03\x01\x01")), False)
    add("fe_sub_04", tools.raw(func_module(b"\x41\x00\xfe\x04\x02\x00\x1a", mem=b"\x03\x01\x01")), False)
    add("fe_sub_4f", tools.raw(func_module(b"\x41\x00\x41\x00\x41\x00\xfe\x4f\x00\x00\x1a",
                                           mem=b"\x03\x01\x01")), False)
    add("fe_sub_0f", tools.raw(func_module(b"\x41\x00\xfe\x0f\x02\x00\x1a", mem=b"\x03\x01\x01")), False)
    add("fe_load_ok_binary", tools.raw(func_module(b"\x41\x00\xfe\x10\x02\x00\x1a", mem=b"\x03\x01\x01")), True)
    add("try_table_truncated", tools.raw(func_module(b"\x1f\x40\x02\x02\x00", tags=[0])), False)
    return cases


def HDR_raw(tools, body):
    return tools.raw(HDR + body)


# ----------------------------------------------------------------------------------------------
# Main
# ----------------------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--clever-bin", default=os.environ.get("CLEVER_BIN", DEFAULT_CLEVER))
    ap.add_argument("--json")
    ap.add_argument("--no-v8", action="store_true")
    ap.add_argument("--no-jit", action="store_true")
    ap.add_argument("--keep", help="keep generated modules in this directory")
    args = ap.parse_args()
    rep = Report()
    with tempfile.TemporaryDirectory() as td:
        if args.keep:
            os.makedirs(args.keep, exist_ok=True)
            td = args.keep
        tools = Tools(args, td)

        # 1. validation
        for name, path, expect in validation_cases(tools):
            got = tools.validate(path) == 0
            rep.check("validation", name, got == expect, f"clever valid={got}, expected {expect}")
            wb = tools.wabt_valid(path)
            rep.check("validation-wabt", name, wb == expect, f"wasm-validate valid={wb}, expected {expect}")
            if tools.v8:
                v = tools.v8_valid(path)
                rep.check("validation-v8", name, v == expect, f"V8 valid={v}, expected {expect}")

        # 2. exception handling execution
        core, noref, store = eh_cases()
        p_core = tools.wat(EH_CORE)
        run_exec_suite(tools, rep, "eh", p_core, core)
        p_noref = tools.wat(EH_NOREF)
        run_exec_suite(tools, rep, "eh", p_noref, noref)
        p_store = tools.wat(EH_STORE)
        run_exec_suite(tools, rep, "eh", p_store, store)

        # 3. atomics execution (shared and unshared memory, memarg offsets 0 and 1)
        atomic_paths = []
        for shared in (True, False):
            for off in (0, 1, 8):
                p = tools.wat(atomics_wat(shared, off))
                atomic_paths.append(p)
                model = AtomicModel(shared, off)
                calls = atomics_calls(model, None)
                run_exec_suite(tools, rep, "atomics", p, calls)
        p_dead = tools.wat(atomics_wat(True, 0))
        run_exec_suite(tools, rep, "atomics", p_dead, deadlock_calls(AtomicModel(True, 0)))

        # 4. AOT-C refuses Wasm 3.0 EH / atomics bodies cleanly
        for p in [p_core, p_noref, p_store] + atomic_paths[:1]:
            st = tools.aot(p)
            rep.check("aot", os.path.basename(p), st == 24, f"aot status {st}, expected 24 (unsupported)")

        # 5. exnref tables are roots of the exception store's collector: an exception parked in a table
        #    survives 600 later ones (the store holds 256) and is still thrown with its payload.
        p_tab = tools.wat("""(module (tag $t (param i32)) (table 1 exnref)
          (func $grab (param i32) (result exnref) (local exnref)
            (block $h (result i32 exnref) (try_table (catch_ref $t $h) (throw $t (local.get 0))) (unreachable))
            (local.set 1) (drop) (local.get 1))
          (func (export "f") (result i32) (local i32)
            (table.set (i32.const 0) (call $grab (i32.const 77)))
            (loop $l (drop (call $grab (local.get 0)))
              (br_if $l (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 1))) (i32.const 600))))
            (block $h (result i32) (try_table (catch $t $h) (throw_ref (table.get (i32.const 0)))) (unreachable))))""")
        rep.check("validation", "exnref_table_valid", tools.validate(p_tab) == 0, "exnref table must validate")
        ld = tools.run(p_tab, [("f", [])])[0]
        rep.check("loader", "exnref_table_root", ld == ("ok", [77]), f"got {ld}, expected 77")

        # 6. JIT + per-call interpreter fallback vs interpreter (stateless calls, fresh instances)
        jit_test = os.path.join(REPO, "out/jit_test")
        if not args.no_jit and os.path.exists(jit_test):
            sys.path.insert(0, HERE)
            import run_jit_diff
            jit_calls = [(e, a, None) for e, a, _, _ in core]
            jit_calls += [(e, a, None) for e, a, _, _ in noref[-2:]] + [("hold", [200], None)]
            def jit_check(path, calls):
                # run_batch -> (export, args, expect, ok, kv, line); require an explicit match=1
                for e, a, _, ok, kv, line in run_jit_diff.run_batch(jit_test, path, calls, False):
                    good = ok and kv.get("match") == "1"
                    rep.check("jit", f"{os.path.basename(path)}:{e}", good, f"JIT vs interpreter: {line}")
                    if good and kv.get("native") == "1":
                        rep.notes["jit calls with a native JIT root"] = rep.notes.get("jit calls with a native JIT root", 0) + 1
            jit_check(p_core, jit_calls[:-3])
            jit_check(p_noref, jit_calls[-3:-1])
            jit_check(p_store, jit_calls[-1:])
            seq = [(e, a, None) for e, a, _, _ in atomics_calls(AtomicModel(True, 0), None) if e != "poke"]
            jit_check(atomic_paths[0], seq)

            # A loop that the JIT could compile natively calls an interpreted thrower 300-1000 times.
            # With catch_ref the module must stay fully interpreted (so the exception store can be
            # collected exactly as in the interpreter); without it the root must stay native and
            # free-on-catch must keep the store empty.
            for name, clause, ref in (("jitroot_ref", "catch_ref $e $h", True), ("jitroot_noref", "catch $e $h", False)):
                res = "(result i32 exnref)" if ref else "(result i32)"
                tail = "(drop)" if ref else ""
                p_root = tools.wat(JIT_ROOT_TMPL % (res, clause, tail))
                calls = [("native_loop", [300], None), ("native_loop", [1000], None), ("one", [5], None)]
                rows = run_jit_diff.run_batch(jit_test, p_root, calls, False)
                for e, a, _, ok, kv, line in rows:
                    good = ok and kv.get("match") == "1" and kv.get("status") == "0"
                    rep.check("jit", f"{name}:{e}{a}", good, f"JIT vs interpreter: {line}")
                native = rows[0][4].get("native") if rows else None
                rep.check("jit", f"{name}:native_root", native == ("0" if ref else "1"),
                          f"native={native}: ref-catch modules must stay interpreted, others native")

    total = sum(s["checks"] for s in rep.suites.values())
    passed = sum(s["pass"] for s in rep.suites.values())
    for name, s in rep.suites.items():
        print(f"  {name:18s} {s['pass']:6d} / {s['checks']:6d}")
    for k, v in rep.notes.items():
        print(f"  (info) {k}: {v}")
    for f in rep.failures[:60]:
        print("FAIL", f)
    print(f"test_wasm3_eh_threads: {passed}/{total} checks passed, {len(rep.failures)} failed")
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"total": total, "pass": passed, "suites": rep.suites, "notes": rep.notes,
                       "failures": rep.failures}, f, indent=1)
    return 0 if not rep.failures else 1


if __name__ == "__main__":
    sys.exit(main())
