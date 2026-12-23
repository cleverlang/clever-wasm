#!/usr/bin/env python3
"""Official WebAssembly spec-testsuite runner for clever-wasm (the Wasm 3.0 core suites).

Runs `.wast` scripts through a converter and `out/spec_driver` (tests/conformance/spec_driver.c), and
scores every assertion against BOTH the fuel-metered verified interpreter and the JIT host (native
ARM64 code when the module compiles, else the host's interpreter fallback).

Suites (--suites, all gated by default):
  core, multi-memory, memory64, bulk-memory, simd, relaxed-simd, exceptions, gc
                            test/core of a WebAssembly/spec checkout (--spec-dir)
  typed-funcrefs            the files of test/core about typed function references (a subset of core)
  legacy-exceptions         test/legacy/exceptions/core of the same checkout
  stack-switching           test/core/stack-switching of a WebAssembly/stack-switching checkout (--ss-dir)
  clever-wasm               this repository's own scripts (tests/conformance/wast): what the official
                            suites leave out: garbage collection under memory pressure,
                            legacy exception interplay, exceptions crossing instances

Converters: `wasm-tools json-from-wast` ($WASM_TOOLS, PATH or out/tools/wasm-tools; install with
`cargo install wasm-tools`), else `wast2json` (wabt), which is also used for the legacy exception
syntax. wabt does not read the GC, stack-switching and some annotation syntax: without wasm-tools
those files count as not converted, which fails a gated suite.

Every assertion ends up in exactly one bucket, with a reason:
  pass                      interpreter AND JIT instance agree with the expected result; a trap must
                            also be of the kind the script names (TRAP_TEXT)
  fail                      counts against the gate
  skip:<reason>             not executable by this harness: malformed text-format modules (there is no
                            text parser; well-formed ones are converted), and scripts that share state
                            between linked instances

Import policy (clever-wasm instantiates one module at a time, with no host linking):
  * no imports                          -> loaded as is
  * only `spectest` imports             -> print functions resolve to a no-result host stub; memory,
                                           table and global imports are bound to a fresh instance of
                                           the spectest item, by rewriting the import section and
                                           prepending a definition to the table / global section
  * functions imported from a registered module, with numeric signatures -> calls go to the exporting
                                           instance through the host interface; exceptions cross it
                                           too (clever_wasm_throw_host), and keep their tag
  * tags imported from a registered module -> the exporting instance's tag
  * any other import from a registered module (shared memories, tables, globals, reference-typed
                                           functions) -> skip:cross_module_import

  python3 tests/conformance/run_wasm3_spec.py [--spec-dir DIR] [--ss-dir DIR] [--suites a,b] [--only SUBSTR]
                                              [--json out/spec/wasm3_spec.json] [--md out/spec/wasm3_spec.md]
Exit status: 0 iff every gated suite (--gate) ran with 0 failures, 0 unconverted files and 0
interpreter/JIT disagreements.
"""
import argparse
import glob
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
DEFAULT_SPEC = "/tmp/wasm-spec-bench/spec/test/core"
DEFAULT_SS = os.environ.get("WASM_STACK_SWITCHING_DIR", "/tmp/wasm-spec-bench/stack-switching/test/core/stack-switching")
ALL_SUITES = ("core,typed-funcrefs,multi-memory,memory64,bulk-memory,simd,relaxed-simd,exceptions,"
              "legacy-exceptions,gc,stack-switching,clever-wasm")
LOCAL_WAST = os.path.join(REPO, "tests/conformance/wast")
TYPED_FUNCREFS = {"br_on_non_null", "br_on_null", "call_ref", "return_call_ref", "ref_as_non_null", "ref", "ref_func",
                  "ref_is_null", "ref_null", "local_init", "table", "table-sub", "type-canon", "type-equivalence",
                  "type-rec", "unreached-valid", "unreached-invalid", "func_ptrs", "elem", "linking", "select", "br_if",
                  "br_table", "return_call_indirect", "call_indirect"}
WASM_TOOLS = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools") or os.path.join(REPO, "out/tools/wasm-tools")
WAST2JSON = shutil.which("wast2json") or "/opt/homebrew/bin/wast2json"
NULL_REF = 0xFFFFFFFFFFFFFFFF
TRAP_TEXT = {"unreachable": {1}, "integer divide by zero": {2}, "integer overflow": {3},
             "invalid conversion to integer": {3}, "out of bounds memory access": {4}, "undefined element": {8, 11},
             "uninitialized element": {9}, "indirect call type mismatch": {10}, "out of bounds table access": {11},
             "null reference": {13, 18}, "null exception reference": {13}, "null structure reference": {18},
             "null array reference": {18}, "null i31 reference": {18}, "null function reference": {18},
             "null continuation reference": {18}, "cast failure": {19}, "out of bounds array access": {27},
             "continuation already consumed": {30}, "GC heap exhausted": {28}}
EXHAUSTION = {6, 7}
UNCAUGHT_EXN = 12
UNHANDLED_SUSPENSION = 29
GLOBALS_WORD = 64  # OFF_GLOBALS in src/vm_layout.clvr
GC_TAG, I31_TAG = 0x47435245, 0x49333130  # top words of object and i31 references (src/vm_gc.clvr)
SPECTEST_MEM = b"\x01\x01\x02"  # i32, min 1, max 2
# kind and valtype -> definition bound in place of a spectest import
SPECTEST_GLOBALS = {"global_i32": b"\x7f\x00\x41\x9a\x05\x0b", "global_i64": b"\x7e\x00\x42\x9a\x05\x0b",
                    "global_f32": b"\x7d\x00\x43\x66\xa6\x26\x44\x0b",
                    "global_f64": b"\x7c\x00\x44\xcd\xcc\xcc\xcc\xcc\xd4\x84\x40\x0b"}
SPECTEST_TABLES = {"table": b"\x70\x01\x0a\x14", "table64": b"\x70\x05\x0a\x14"}
# Every wabt feature EXCEPT `--enable-compact-imports` (included by `--enable-all`): that encoding is a
# wabt extension no Wasm 3.0 engine accepts (wabt's own wasm-validate rejects it), so grouped imports
# would be scored against a non-standard binary.
WAST_FEATURES = ["--enable-threads", "--enable-function-references", "--enable-gc", "--enable-code-metadata",
                 "--enable-custom-page-sizes", "--enable-wide-arithmetic"]

RC = {0: "OK", 1: "TRAP_UNREACHABLE", 2: "TRAP_DIV_BY_ZERO", 3: "TRAP_INT_OVERFLOW", 4: "TRAP_MEM_OOB",
      5: "TRAP_OUT_OF_FUEL", 6: "TRAP_CALL_STACK_OVERFLOW", 7: "TRAP_VALUE_STACK_OVERFLOW",
      8: "TRAP_INDIRECT_CALL_OOB", 9: "TRAP_INDIRECT_CALL_NULL", 10: "TRAP_INDIRECT_CALL_TYPE",
      11: "TRAP_TABLE_OOB", 12: "TRAP_UNCAUGHT_EXN", 13: "TRAP_NULL_EXNREF", 15: "TRAP_EXN_STORE_FULL",
      18: "TRAP_NULL_REF", 19: "TRAP_CAST", 27: "TRAP_ARRAY_OOB", 28: "TRAP_GC_HEAP_FULL",
      29: "TRAP_UNHANDLED_TAG", 30: "TRAP_CONT_CONSUMED", 20: "ERR_EXPORT_NOT_FOUND", 22: "ERR_WORKSPACE_TOO_SMALL",
      23: "ERR_MEM_BUF_TOO_SMALL", 24: "ERR_UNSUPPORTED_RUNTIME", 145: "ERR_CAPACITY_EXCEEDED"}


def rcn(rc):
    return RC.get(rc, f"RC_{rc}")


# ---------------------------------------------------------------- minimal binary parsing

def leb(data, p, signed=False):
    r = s = 0
    while True:
        b = data[p]
        p += 1
        r |= (b & 0x7F) << s
        s += 7
        if not b & 0x80:
            if signed and b & 0x40:
                r -= 1 << s
            return r, p


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def sections(data):
    p = 8
    while p < len(data):
        sid = data[p]
        size, q = leb(data, p + 1)
        yield sid, q, q + size, p
        p = q + size


def skip_limits(data, p):
    flags = data[p]
    p += 1
    _, p = leb(data, p)
    if flags & 1:
        _, p = leb(data, p)
    if flags & 8:  # custom page size
        _, p = leb(data, p)
    return p


def skip_valtype(data, p):
    if data[p] in (0x63, 0x64):  # (ref null? heaptype)
        return leb(data, p + 1, signed=True)[1]
    return p + 1


def analyze(data):
    """Returns (imports, {kind: {exported name: index}}); imports = [(module, name, kind, entry_start, desc_start, end)]."""
    imports, exports = [], {0: {}, 3: {}}
    for sid, start, end, _ in sections(data):
        if sid not in (2, 7):
            continue
        cnt, p = leb(data, start)
        for _ in range(cnt):
            e0 = p
            names = []
            for _ in range(1 if sid == 7 else 2):
                n, p = leb(data, p)
                names.append(data[p:p + n].decode("utf-8", "replace"))
                p += n
            kind, p = data[p], p + 1
            if sid == 7:
                idx, p = leb(data, p)
                exports.setdefault(kind, {})[names[0]] = idx
                continue
            d0 = p
            if kind in (0, 4):
                p = leb(data, p + (kind == 4))[1]
            elif kind == 1:
                p = skip_limits(data, skip_valtype(data, p))
            elif kind == 2:
                p = skip_limits(data, p)
            else:
                p = skip_valtype(data, p) + 1
            imports.append((names[0], names[1], kind, e0, d0, p))
    return imports, exports


def func_types(data):
    """type index -> (params, results) with numeric types only, else None."""
    types = []

    def vec(p):
        n, p = leb(data, p)
        out, numeric = [], True
        for _ in range(n):
            q = skip_valtype(data, p)
            numeric &= 0x7C <= data[p] <= 0x7F
            out.append(data[p])
            p = q
        return (out if numeric else None), p

    def sub_type(p):
        if data[p] in (0x4F, 0x50):
            n, p = leb(data, p + 1)
            for _ in range(n):
                p = leb(data, p)[1]
        form, p = data[p], p + 1
        if form == 0x60:
            a, p = vec(p)
            r, p = vec(p)
            types.append((a, r) if a is not None and r is not None else None)
            return p
        types.append(None)
        if form == 0x5D:
            return leb(data, p, signed=True)[1]
        n, p = leb(data, p) if form == 0x5F else (1, p)
        for _ in range(n):
            p = skip_valtype(data, p) + 1
        return p

    for sid, start, _, _ in sections(data):
        if sid == 1:
            cnt, p = leb(data, start)
            for _ in range(cnt):
                if data[p] == 0x4E:
                    n, p = leb(data, p + 1)
                    for _ in range(n):
                        p = sub_type(p)
                else:
                    p = sub_type(p)
    return types


def bind_spectest(data, imports):
    """Bind spectest memory / table / global imports to fresh definitions of the spectest items.

    Returns (module, None) or (None, reason) when an import does not match the spectest item. Imports
    precede definitions in every index space, so prepending the definitions keeps all indices."""
    body, n, tables, globs = bytearray(), 0, [], []
    for mod, name, kind, e0, d0, d1 in imports:
        desc = data[d0:d1]
        if kind == 2:
            if not spectest_memory_ok(data, d0):
                return None, "memory"
            body += data[e0:d0] + SPECTEST_MEM
        elif kind == 1:
            want = SPECTEST_TABLES.get(name)
            flags, (mn, p) = desc[1], leb(desc, 2)
            mx = leb(desc, p)[0] if flags & 1 else 20
            if want is None or desc[0] != 0x70 or (flags ^ want[1]) & 4 or mn > 10 or mx < 20:
                return None, "table"
            tables.append(want)
            continue
        elif kind == 3:
            want = SPECTEST_GLOBALS.get(name)
            if want is None or want[:2] != desc:
                return None, "global"
            globs.append(want)
            continue
        else:
            body += data[e0:d1]
        n += 1
    new = {2: uleb(n) + bytes(body), 4: tables, 6: globs}
    out, done = bytearray(data[:8]), set()
    order = {1: 1, 2: 2, 3: 3, 4: 4, 5: 5, 13: 6, 6: 7, 7: 8, 8: 9, 9: 10, 12: 11, 10: 12, 11: 13}

    def flush(limit):
        for sid in (4, 6):
            if new[sid] and sid not in done and order[sid] < limit:
                done.add(sid)
                b = uleb(len(new[sid])) + b"".join(new[sid])
                out.extend(bytes([sid]) + uleb(len(b)) + b)
    for sid, start, end, hdr in sections(data):
        if sid == 0:
            out += data[hdr:end]
            continue
        flush(order[sid])
        if sid == 2:
            b = new[2]
        elif sid in (4, 6) and new[sid]:
            cnt, p = leb(data, start)
            b = uleb(cnt + len(new[sid])) + b"".join(new[sid]) + data[p:end]
            done.add(sid)
        else:
            out += data[hdr:end]
            continue
        out += bytes([sid]) + uleb(len(b)) + b
    flush(99)
    return bytes(out), None


def spectest_memory_ok(data, d0):
    flags = data[d0]
    if flags & 4:
        return False  # i64 import of the i32 spectest memory: unlinkable
    mn, p = leb(data, d0 + 1)
    mx = leb(data, p)[0] if flags & 1 else None
    return mn <= 1 and (mx is None or mx >= 2)


# ---------------------------------------------------------------- values

M32, M64 = 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF
NULLS = {"refnull", "nullref", "nullfuncref", "nullexternref", "nullexnref", "nullcontref"}
REFS = {"funcref", "externref", "anyref", "eqref", "i31ref", "structref", "arrayref", "exnref", "contref"}
LANE_BITS = {"i8": 8, "i16": 16, "i32": 32, "f32": 32, "i64": 64, "f64": 64}


def encode_arg(a):
    """The operand-stack slots of an argument (a v128 is (low, high)), or None."""
    t, v = a["type"], a.get("value")
    if t in ("i32", "f32"):
        return [int(v) & M32]
    if t in ("i64", "f64"):
        return [int(v) & M64]
    if t == "v128":
        w = LANE_BITS[a["lane_type"]]
        x = sum((int(lane) & ((1 << w) - 1)) << (w * i) for i, lane in enumerate(v))
        return [x & M64, x >> 64]
    if t in NULLS or (t in REFS and v == "null"):
        return [NULL_REF]
    if t in REFS and v is not None:
        return [int(v) & M64]
    return None


def width(e):
    return width(e["values"][0]) if e["type"] == "either" else 2 if e["type"] == "v128" else 1


def match_float(x, v, bits):
    if not str(v).startswith("nan:"):
        return x == int(v) & ((1 << bits) - 1)
    quiet = 0x7FC00000 if bits == 32 else 0x7FF8000000000000
    mask = (1 << (bits - 1)) - 1 if v == "nan:canonical" else quiet
    return x & mask == quiet


def match_val(slots, e):
    t, v, x = e["type"], e.get("value"), slots[0]
    if t == "either":
        return any(match_val(slots, alt) for alt in e["values"])
    if t == "v128":
        w = LANE_BITS[e["lane_type"]]
        full = slots[0] | slots[1] << 64
        lanes = [(full >> (w * i)) & ((1 << w) - 1) for i in range(128 // w)]
        return len(v) == len(lanes) and all(match_float(a, b, w) for a, b in zip(lanes, v))
    if t in ("i32", "f32"):
        return match_float(x & M32, v, 32)
    if t in ("i64", "f64"):
        return match_float(x, v, 64)
    if t in NULLS or v == "null":
        return x == NULL_REF
    if t == "funcref":
        # A script result is the bare `(ref.func)`, any function. wast2json writes it as value "0", which
        # is not an index: the text format has no way to name an expected function.
        return x != NULL_REF and x >> 32 not in (GC_TAG, I31_TAG)
    if v is not None:
        return x == int(v) & M64
    if x == NULL_REF:
        return False
    if t == "i31ref":
        return x >> 32 == I31_TAG
    if t in ("structref", "arrayref"):
        return x >> 32 == GC_TAG
    if t == "eqref":
        return x >> 32 in (GC_TAG, I31_TAG)
    return True


def match_all(slots, exp):
    if len(slots) != sum(map(width, exp)):
        return False
    at = 0
    for e in exp:
        if not match_val(slots[at:at + width(e)], e):
            return False
        at += width(e)
    return True


def trap_kinds(text):
    """Trap codes a script's trap text allows (None: any trap)."""
    for k, v in TRAP_TEXT.items():
        if (text or "").startswith(k):
            return v
    return None


# ---------------------------------------------------------------- driver

class Driver:
    def __init__(self, path):
        self.path = path
        self.proc = None

    def start(self):
        self.proc = subprocess.Popen([self.path, "session"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, bufsize=1)

    def send(self, line):
        if self.proc is None or self.proc.poll() is not None:
            self.start()
        try:
            self.proc.stdin.write(line + "\n")
            self.proc.stdin.flush()
            out = self.proc.stdout.readline()
        except (BrokenPipeError, OSError):
            out = ""
        if not out:
            code = self.proc.wait(timeout=5)
            self.proc = None
            return None, f"driver_crash(exit={code})"
        return out.split(), None

    def close(self):
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.stdin.write("QUIT\n")
                self.proc.stdin.flush()
                self.proc.wait(timeout=5)
            except Exception:
                self.proc.kill()
        self.proc = None


# ---------------------------------------------------------------- one .wast file

KINDS = ("assert_return", "assert_trap", "assert_exception", "assert_suspension", "assert_exhaustion", "assert_invalid",
         "assert_malformed", "assert_uninstantiable", "assert_unlinkable", "module")
IS_TRAP = set(range(1, 20)) - {5} | {27, 28, 29, 30}


def convert(path, js, legacy):
    """Convert `path` to a JSON script `js` next to its modules. Returns an error message or None."""
    err = "no converter (install wasm-tools or wabt)"
    if not legacy and os.path.exists(WASM_TOOLS):
        r = subprocess.run([WASM_TOOLS, "json-from-wast", path, "-o", js, "--wasm-dir", os.path.dirname(js)],
                           capture_output=True, text=True)
        if r.returncode == 0:
            return None
        err = "wasm-tools: " + " ".join(r.stderr.split())[:200]
    if os.path.exists(WAST2JSON):
        r = subprocess.run([WAST2JSON, *([] if legacy else WAST_FEATURES), path, "-o", js], capture_output=True, text=True)
        if r.returncode == 0:
            return None
        if "no converter" in err:
            err = (r.stderr.strip().splitlines() or ["?"])[0]
        # A modern-syntax file in the legacy directory.
        if legacy and os.path.exists(WASM_TOOLS):
            return convert(path, js, False)
    return err


def run_wast(path, work, driver, legacy=False):
    base = os.path.basename(path)
    js = os.path.join(work, base + ".json")
    res = {"file": base, "counts": Counter(), "reasons": Counter(), "fail_samples": [], "diffs": 0,
           "native_calls": 0, "calls": 0, "modules": 0, "modules_jit": 0, "interp_calls": []}
    err = convert(path, js, legacy)
    if err:
        res["convert_error"] = err
        return res
    script = json.load(open(js))
    slots = {}          # module key -> state dict
    names = {}          # wast module name -> key
    registered = {}     # `register ... as` name -> module key
    current = None
    next_slot = 0

    def bucket(kind, outcome, reason, detail=None):
        res["counts"][(kind, outcome)] += 1
        res["reasons"][(kind, outcome, reason)] += 1
        if outcome == "fail" and len(res["fail_samples"]) < 30:
            res["fail_samples"].append({"kind": kind, "reason": reason, "detail": detail})

    def tainted(st):
        return st.get("tainted") or any(tainted(d) for d in st.get("deps", ()))

    def link_functions(data, imports):
        """`slot:function` of each function import (`-` for spectest) and `Tslot:tag` of each tag import, or
        None if an import is not linkable here; and the instances linked to."""
        links, deps, types = [], [], func_types(data)
        for mod, name, kind, _, d0, _ in imports:
            if mod == "spectest":
                if kind == 0:
                    links.append("-")
                continue
            exp = slots.get(registered.get(mod))
            tidx = leb(data, d0 + (kind == 4))[0] if kind in (0, 4) else None
            if (tidx is None or exp is None or not exp.get("ok") or exp.get("evicted") or tainted(exp) or
                    name not in exp["exports"].get(kind, {}) or types[tidx] is None):
                return None, deps
            deps.append(exp)
            links.append(f"{'T' if kind == 4 else ''}{exp['slot']}:{exp['exports'][kind][name]}")
        return links, deps

    def load(cmd, gate=True):
        """Instantiate a module; with `gate`, one that must instantiate counts as a `module` check."""
        nonlocal next_slot, current
        wf = os.path.join(work, cmd["filename"])
        data = open(wf, "rb").read()
        imports, exports = analyze(data)
        st = {"file": cmd["filename"], "ok": False, "exports": exports}
        links, st["deps"] = link_functions(data, imports)
        if links is None:
            st["skip"] = "cross_module_import"
            # The skipped importer could have written the exporter's memory / table / globals
            # (active segments, start function): later results of the exporter are not scorable.
            for i in imports:
                exporter = slots.get(registered.get(i[0]))
                if exporter is not None:
                    exporter["tainted"] = True
        elif any(i[2] not in (0, 4) for i in imports):
            data, why = bind_spectest(data, imports)
            if why:
                st["skip"] = "unlinkable_spectest_" + why
            else:
                wf = wf + ".bound.wasm"
                open(wf, "wb").write(data)
        if "skip" not in st:
            # Registered instances keep their slot: later modules may still be linked to them.
            pinned = {slots[k].get("slot") for k in registered.values() if k in slots}
            for _ in range(16):
                slot = next_slot
                next_slot = (next_slot + 1) % 16
                if slot not in pinned:
                    break
            for k in [k for k, v in slots.items() if v.get("slot") == slot]:
                slots[k]["evicted"] = True
            driver.send(f"LINK {slot} " + " ".join(links))
            out, err = driver.send(f"LOAD {slot} {wf}")
            st["slot"] = slot
            if err:
                st["load_rc"] = err
            else:
                li, lj, cst = int(out[1]), int(out[2]), int(out[3])
                st["load_rc"] = (li, lj)
                st["ok"] = li == 0 and lj == 0
                st["compile_rc"] = cst
                if st["ok"]:
                    res["modules"] += 1
                    res["modules_jit"] += cst == 0
        key = (cmd["filename"], cmd.get("line"))
        slots[key] = st
        current = key
        if cmd.get("name"):
            names[cmd["name"]] = key
        if gate:
            if "skip" in st:
                bucket("module", "skip", st["skip"])
            elif st["ok"]:
                bucket("module", "pass", "instantiated")
            else:
                bucket("module", "fail", f"module_load_failed({st['load_rc']})", {"line": cmd.get("line"), "file": st["file"]})
        return st

    def module_state(action):
        key = names.get(action["module"]) if action.get("module") else current
        return slots.get(key) if key else None

    def get_global(kind, cmd, act, st, expected):
        if act["field"] not in st["exports"][3] or not expected or any(width(e) != 1 for e in expected[0]):
            bucket(kind, "skip", "get_unsupported")
            return
        out, err = driver.send(f"WORD {st['slot']} {GLOBALS_WORD + st['exports'][3][act['field']]}")
        ok = not err and all(any(match_all([int(x)], alt) for alt in expected) for x in out[1:3])
        bucket(kind, "pass" if ok else "fail", "get", {"line": cmd.get("line"), "field": act["field"], "got": out})

    def invoke(kind, cmd, expected=None):
        act = cmd["action"]
        st = module_state(act)
        if st is None:
            bucket(kind, "skip", "no_module")
            return
        if "skip" in st:
            bucket(kind, "skip", st["skip"])
            return
        if st.get("evicted"):
            bucket(kind, "skip", "slot_evicted")
            return
        if tainted(st):
            bucket(kind, "skip", "cross_module_state")
            return
        if not st["ok"]:
            bucket(kind, "fail", f"module_load_failed({st['load_rc']})", st["file"])
            return
        if act["type"] != "invoke":
            get_global(kind, cmd, act, st, expected)
            return
        args = [encode_arg(a) for a in act.get("args", [])]
        if any(a is None for a in args):
            bucket(kind, "skip", "arg_type_unsupported")
            return
        args = [x for a in args for x in a]
        name = act["field"].encode("utf-8").hex() or "-"
        out, err = driver.send(f"CALL {st['slot']} {name} {len(args)} " + " ".join(map(str, args)))
        if err:
            bucket(kind, "fail", err, act["field"])
            for v in slots.values():
                v["evicted"] = True
            return
        si, sj, native, ni = int(out[1]), int(out[2]), int(out[3]), int(out[4])
        ri = [] if out[5] == "-" else [int(x) for x in out[5].split(",")]
        rj = [] if out[7] == "-" else [int(x) for x in out[7].split(",")]
        res["calls"] += 1
        res["native_calls"] += native
        if not native and len(res["interp_calls"]) < 30:
            res["interp_calls"].append({"line": cmd.get("line"), "field": act["field"]})
        if kind == "action":
            res["counts"][("action", "executed")] += 1
            return
        if kind == "assert_return":
            def ok(rc, r):
                return rc == 0 and any(match_all(r, alt) for alt in expected)
        elif kind == "assert_trap":
            want = trap_kinds(cmd.get("text"))

            def ok(rc, r):
                return rc in (want or IS_TRAP)
        else:
            want = {"assert_exhaustion": EXHAUSTION, "assert_exception": {UNCAUGHT_EXN},
                    "assert_suspension": {UNHANDLED_SUSPENSION}}[kind]

            def ok(rc, r):
                return rc in want
        ok_i, ok_j = ok(si, ri), ok(sj, rj)
        if ok_i != ok_j or si != sj or (si == 0 and ri != rj and not (ok_i and ok_j)):
            res["diffs"] += 1
        if ok_i and ok_j:
            bucket(kind, "pass", "ok")
        else:
            why = "wrong_result" if si == 0 and sj == 0 else f"status(i={rcn(si)},j={rcn(sj)})"
            bucket(kind, "fail", why, {"line": cmd.get("line"), "field": act["field"], "args": args,
                                       "expected": expected, "interp": [si, ri], "jit": [sj, rj],
                                       "native": native, "text": cmd.get("text")})

    defs = {}           # module_definition name -> command
    for cmd in script["commands"]:
        t = cmd["type"]
        if t == "module" and cmd.get("definition"):
            t = "module_definition"  # wast2json's spelling: validated, not instantiated
        if t == "instance":  # wast2json's spelling of `module instance`
            cmd, t = dict(cmd, module=cmd.get("definition")), "module_instance"
        if t == "module_instance":
            cmd = dict(defs[cmd.get("module")], name=cmd.get("instance"), line=cmd.get("line"))
            t = "module"
        if cmd.get("module_type", "binary") != "binary":
            # `module quote`: convert the well-formed ones.
            src = os.path.join(work, cmd["filename"])
            made = t != "assert_malformed" and os.path.exists(WASM_TOOLS) and subprocess.run(
                [WASM_TOOLS, "parse", src, "-o", src + ".wasm"], capture_output=True).returncode == 0
            if not made:
                bucket(t, "skip", "text_format")
                current = None if t == "module" else current
                continue
            cmd = dict(cmd, filename=cmd["filename"] + ".wasm")
        if t == "module":
            load(cmd)
        elif t == "module_definition":
            defs[cmd.get("name")] = cmd
            out, err = driver.send(f"VALIDATE {os.path.join(work, cmd['filename'])}")
            good = not err and int(out[1]) == 0
            bucket("module", "pass" if good else "fail", "definition", {"line": cmd.get("line"), "file": cmd["filename"]})
        elif t == "register":
            registered[cmd.get("as")] = names.get(cmd["name"]) if cmd.get("name") else current
        elif t == "action":
            invoke("action", cmd)
        elif t == "assert_return":
            # `expected` is one result vector; wast2json writes `(either ...)` as a list of alternatives
            alts = [[e] for e in cmd["either"]] if "either" in cmd else [cmd.get("expected", [])]
            invoke(t, cmd, alts)
        elif t in ("assert_exception", "assert_suspension", "assert_exhaustion") or (t == "assert_trap" and "filename" not in cmd):
            invoke(t, cmd)
        elif t in ("assert_invalid", "assert_malformed"):
            out, err = driver.send(f"VALIDATE {os.path.join(work, cmd['filename'])}")
            if err:
                bucket(t, "fail", err, cmd["filename"])
            elif int(out[1]) != 0:
                bucket(t, "pass", "rejected")
            else:
                bucket(t, "fail", f"accepted({cmd.get('text', '')})", {"line": cmd.get("line"), "file": cmd["filename"]})
        elif t in ("assert_uninstantiable", "assert_trap"):
            t = "assert_uninstantiable"
            before = current
            st = load(cmd, gate=False)
            current = before
            rc, want = st.get("load_rc"), trap_kinds(cmd.get("text")) or IS_TRAP
            if "skip" in st:
                bucket(t, "skip", st["skip"])
            elif isinstance(rc, tuple) and rc[0] in want and rc[1] in want:
                bucket(t, "pass", "trapped")
            else:
                bucket(t, "fail", f"load_rc={rc}", {"line": cmd.get("line"), "text": cmd.get("text")})
        elif t == "assert_unlinkable":
            bucket(t, "skip", "linking")
        else:
            bucket(t, "skip", "command_" + t)
    return res


# ---------------------------------------------------------------- suites & receipts

def build_driver(out):
    cmd = ["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I" + os.path.join(REPO, "jit")]
    if platform.machine() in ("x86_64", "AMD64"):
        gen, build = os.path.join(REPO, "out/jit_x86_64"), "tools/build_jit_x86_64.sh"
        cmd += ["-march=native"]
        objs = [os.path.join(gen, o) for o in ("cw_interp.c", "cw_jit_x86_64.c")]
        objs += [os.path.join(REPO, "jit", o) for o in ("jit_host_x86_64.c", "jit_cache_x86_64.c")]
    else:
        gen, build = os.path.join(REPO, "out/jit"), "tools/build_jit_bin.sh"
        objs = [os.path.join(gen, o) for o in ("cw_interp.o", "cw_jit.o", "jit_host.o", "jit_cache.o")]
    missing = [o for o in objs if not os.path.exists(o)]
    if missing:
        sys.exit(f"run_wasm3_spec: missing {missing}; run {build} first")
    cmd += ["-I" + gen, os.path.join(REPO, "tests/conformance/spec_driver.c")] + objs + ["-lm", "-o", out]
    subprocess.run(cmd, check=True)


def summarize(files):
    tot = Counter()
    reasons = Counter()
    for f in files:
        for (k, o), n in f["counts"].items():
            tot[(k, o)] += n
        for key, n in f["reasons"].items():
            reasons[key] += n
    return tot, reasons


def outcome_totals(tot):
    agg = Counter()
    for (k, o), n in tot.items():
        if o != "executed":
            agg[o] += n
    return agg


def sh(*c):
    try:
        return subprocess.run(list(c), capture_output=True, text=True).stdout.strip()
    except OSError:
        return "?"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--spec-dir", default=DEFAULT_SPEC, help="WebAssembly/spec test/core directory")
    ap.add_argument("--ss-dir", default=DEFAULT_SS, help="stack-switching test/core/stack-switching directory")
    ap.add_argument("--suites", default=ALL_SUITES)
    ap.add_argument("--gate", default="", help="suites that must be clean (default: every suite run)")
    ap.add_argument("--driver", default=os.path.join(REPO, "out/spec_driver"))
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--only", default="", help="substring filter on .wast file names")
    ap.add_argument("--json", default=os.path.join(REPO, "out/spec/wasm3_spec.json"))
    ap.add_argument("--md", default=os.path.join(REPO, "out/spec/wasm3_spec.md"))
    args = ap.parse_args()
    if not os.path.isdir(args.spec_dir):
        sys.exit(f"run_wasm3_spec: no spec checkout at {args.spec_dir} "
                 "(git clone https://github.com/WebAssembly/spec and pass --spec-dir spec/test/core)")
    args.gate = args.gate or args.suites
    if not args.no_build:
        build_driver(args.driver)
    spec_root = os.path.abspath(os.path.join(args.spec_dir, "../.."))
    meta = {
        "date": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
        "clever_wasm_commit": sh("git", "-C", REPO, "rev-parse", "--short=12", "HEAD"),
        "clever_wasm_dirty": bool(sh("git", "-C", REPO, "status", "--porcelain", "--untracked-files=no")),
        "spec_dir": os.path.abspath(args.spec_dir),
        "spec_commit": sh("git", "-C", spec_root, "log", "-1", "--format=%h %s"),
        "wasm_tools": sh(WASM_TOOLS, "--version"),
        "wast2json": sh(WAST2JSON, "--version"),
    }
    suites = []
    driver = Driver(args.driver)
    t0 = time.time()
    with tempfile.TemporaryDirectory(prefix="cw_wasm3_spec_") as tmp:
        for suite in [s for s in args.suites.split(",") if s]:
            d = {"core": args.spec_dir, "typed-funcrefs": args.spec_dir, "stack-switching": args.ss_dir,
                 "clever-wasm": LOCAL_WAST,
                 "legacy-exceptions": os.path.join(args.spec_dir, "../legacy/exceptions/core")
                 }.get(suite, os.path.join(args.spec_dir, suite))
            files = []
            for p in sorted(glob.glob(os.path.join(d, "*.wast"))):
                if args.only and args.only not in os.path.basename(p):
                    continue
                if suite == "typed-funcrefs" and os.path.basename(p)[:-5] not in TYPED_FUNCREFS:
                    continue
                work = os.path.join(tmp, suite, os.path.basename(p)[:-5])
                os.makedirs(work, exist_ok=True)
                files.append(run_wast(p, work, driver, legacy=suite == "legacy-exceptions"))
            tot, reasons = summarize(files)
            suites.append({"suite": suite, "dir": d, "files": files, "totals": tot, "reasons": reasons,
                           "outcomes": outcome_totals(tot), "diffs": sum(f["diffs"] for f in files),
                           "calls": sum(f["calls"] for f in files),
                           "native_calls": sum(f["native_calls"] for f in files),
                           "modules": sum(f["modules"] for f in files),
                           "modules_jit": sum(f["modules_jit"] for f in files),
                           "convert_errors": {f["file"]: f["convert_error"] for f in files if "convert_error" in f}})
    driver.close()
    meta["seconds"] = round(time.time() - t0, 1)

    # ---- report
    lines = ["# clever-wasm official spec conformance (Wasm 3.0)", ""]
    for k, v in meta.items():
        lines.append(f"- **{k}**: `{v}`")
    lines += ["", "| Suite | .wast | pass | fail | skip | unconverted | interp≠JIT | calls (native) | modules (JIT-compiled) |",
              "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    gate_ok = True
    for s in suites:
        o = s["outcomes"]
        lines.append(f"| `{s['suite']}` | {len(s['files'])} | {o['pass']} | {o['fail']} | {o['skip']} | "
                     f"{len(s['convert_errors'])} | {s['diffs']} | {s['calls']} ({s['native_calls']}) | {s['modules']} ({s['modules_jit']}) |")
        if s["suite"] in args.gate.split(",") and (o["fail"] or s["diffs"] or s["convert_errors"] or not s["files"]):
            gate_ok = False
    for s in suites:
        lines += ["", f"## `{s['suite']}` by assertion kind", "",
                  "| kind | pass | fail | skip |", "|---|---:|---:|---:|"]
        for k in KINDS:
            row = Counter()
            for (kk, o), n in s["totals"].items():
                if kk == k:
                    row[o] += n
            if sum(row.values()):
                lines.append(f"| {k} | {row['pass']} | {row['fail']} | {row['skip']} |")
        other = [(key, n) for key, n in s["reasons"].items() if key[1] != "pass"]
        if other:
            lines += ["", "| kind | outcome | reason | count |", "|---|---|---|---:|"]
            for (k, o, r), n in sorted(other, key=lambda x: (-x[1], x[0])):
                lines.append(f"| {k} | {o} | `{r}` | {n} |")
        if s["convert_errors"]:
            lines += ["", "Not converted: " +
                      ", ".join(f"`{f}`" for f in sorted(s["convert_errors"]))]
        bad = [f for f in s["files"] if any(o == "fail" for (_, o) in f["counts"])]
        if bad:
            lines += ["", "Failing files: " + ", ".join(
                f"`{f['file']}` ({sum(n for (_, o), n in f['counts'].items() if o == 'fail')})" for f in bad)]
    lines += ["", f"**Gate ({args.gate})**: {'PASS' if gate_ok else 'FAIL'} — 0 failures, 0 unconverted files and 0 interpreter/JIT disagreements required."]
    if not os.path.exists(WASM_TOOLS):
        lines.append("wasm-tools was not found: wast2json cannot convert every file. Set $WASM_TOOLS for a complete run.")
    report = "\n".join(lines) + "\n"
    print(report)
    os.makedirs(os.path.dirname(args.json), exist_ok=True)
    os.makedirs(os.path.dirname(args.md), exist_ok=True)
    open(args.md, "w").write(report)

    def jsonable(c):
        return {"|".join(map(str, k)) if isinstance(k, tuple) else k: v for k, v in c.items()}
    out = {"meta": meta, "gate": args.gate, "gate_ok": gate_ok, "suites": []}
    for s in suites:
        out["suites"].append({
            "suite": s["suite"], "dir": s["dir"], "outcomes": dict(s["outcomes"]), "totals": jsonable(s["totals"]),
            "reasons": jsonable(s["reasons"]), "diffs": s["diffs"], "calls": s["calls"],
            "native_calls": s["native_calls"], "modules": s["modules"], "modules_jit": s["modules_jit"],
            "convert_errors": s["convert_errors"],
            "files": [{"file": f["file"], "counts": jsonable(f["counts"]), "diffs": f["diffs"],
                       "calls": f["calls"], "native_calls": f["native_calls"], "modules": f["modules"],
                       "modules_jit": f["modules_jit"], "interp_calls": f["interp_calls"],
                       "fail_samples": f["fail_samples"], **({"convert_error": f["convert_error"]}
                                                            if "convert_error" in f else {})} for f in s["files"]]})
    json.dump(out, open(args.json, "w"), indent=1)
    return 0 if gate_ok else 1


if __name__ == "__main__":
    sys.exit(main())
