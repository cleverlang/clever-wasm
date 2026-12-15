#!/usr/bin/env python3
"""Official WebAssembly spec-testsuite runner for clever-wasm (Wasm 2.0 + 3.0 multi-memory + memory64).

Runs `.wast` scripts from a WebAssembly/spec checkout (default: test/core, test/core/multi-memory,
test/core/memory64) through `wast2json` and `out/spec_driver` (tests/conformance/spec_driver.c), and
scores every assertion against BOTH the fuel-metered verified interpreter and the JIT host (native
ARM64 code when the module compiles, else the host's interpreter fallback).

Every assertion ends up in exactly one bucket, with a reason:
  pass                      interpreter AND JIT instance agree with the expected result
  fail                      in-scope failure (counts against the gate)
  fail_out_of_scope:<f>     failure in a module that uses a proposal clever-wasm does not implement
                            (table64, GC types, exception tags, v128) -- reported, not gated
  skip:<reason>             not executable by this harness (text-format modules, cross-module
                            linking, `get` actions, unlinkable/exception assertions, ...)

Import policy (clever-wasm instantiates one module at a time, with no host linking):
  * no imports                          -> loaded as is
  * only `spectest` imports             -> print functions resolve to a no-result host stub; the
                                           `spectest.memory` import is bound to a fresh instance of
                                           the spectest memory type (i32, 1..2 pages) by rewriting the
                                           import's limits; table / global imports are skipped
  * anything imported from another module (registered with `register`) -> skip:cross_module_import

  python3 tests/conformance/run_wasm3_spec.py [--spec-dir DIR] [--suites multi-memory,memory64,core]
                                              [--json out/spec/wasm3_spec.json] [--md out/spec/wasm3_spec.md]
Exit status: 0 iff the gated suites (--gate, default multi-memory,memory64) have 0 in-scope failures and
0 interpreter/JIT disagreements.
"""
import argparse
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
DEFAULT_SPEC = "/tmp/wasm-spec-bench/spec/test/core"
WAST2JSON = shutil.which("wast2json") or "/opt/homebrew/bin/wast2json"
NULL_REF = 0xFFFFFFFFFFFFFFFF
TRAPS = {1, 2, 3, 4, 6, 7, 8, 9, 10, 11}
EXHAUSTION = {6, 7}
SPECTEST_MEM = b"\x01\x01\x02"  # i32, min 1, max 2
# Every wabt feature EXCEPT `--enable-compact-imports` (included by `--enable-all`): that encoding is a
# wabt extension no Wasm 3.0 engine accepts (wabt's own wasm-validate rejects it), so grouped imports
# would be scored against a non-standard binary.
WAST_FEATURES = ["--enable-threads", "--enable-function-references", "--enable-gc", "--enable-code-metadata",
                 "--enable-custom-page-sizes", "--enable-wide-arithmetic"]

RC = {0: "OK", 1: "TRAP_UNREACHABLE", 2: "TRAP_DIV_BY_ZERO", 3: "TRAP_INT_OVERFLOW", 4: "TRAP_MEM_OOB",
      5: "TRAP_OUT_OF_FUEL", 6: "TRAP_CALL_STACK_OVERFLOW", 7: "TRAP_VALUE_STACK_OVERFLOW",
      8: "TRAP_INDIRECT_CALL_OOB", 9: "TRAP_INDIRECT_CALL_NULL", 10: "TRAP_INDIRECT_CALL_TYPE",
      11: "TRAP_TABLE_OOB", 20: "ERR_EXPORT_NOT_FOUND", 22: "ERR_WORKSPACE_TOO_SMALL",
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
    return flags, p


def skip_valtype(data, p):
    b = data[p]
    if b in (0x63, 0x64):  # (ref null? heaptype)
        _, p = leb(data, p + 1, signed=True)
        return p, True
    return p + 1, False


def analyze(data):
    """Returns (imports, features) where imports = [(module, name, kind, desc_start, desc_end)]."""
    imports, feats = [], set()
    try:
        for sid, start, end, _ in sections(data):
            if sid == 1:
                cnt, p = leb(data, start)
                for _ in range(cnt):
                    if data[p] != 0x60:
                        feats.add("gc_types")
                        break
                    p += 1
                    for _ in range(2):
                        n, p = leb(data, p)
                        for _ in range(n):
                            if data[p] == 0x7B:
                                feats.add("v128")
                            p, gc = skip_valtype(data, p)
                            if gc:
                                feats.add("gc_types")
            elif sid == 2:
                cnt, p = leb(data, start)
                for _ in range(cnt):
                    n, p = leb(data, p)
                    mod = data[p:p + n].decode("utf-8", "replace")
                    p += n
                    n, p = leb(data, p)
                    name = data[p:p + n].decode("utf-8", "replace")
                    p += n
                    kind = data[p]
                    d0 = p + 1
                    if kind == 0:
                        _, p = leb(data, d0)
                    elif kind == 1:
                        p, _ = skip_valtype(data, d0)
                        flags, p = skip_limits(data, p)
                        if flags & 4:
                            feats.add("table64")
                    elif kind == 2:
                        _, p = skip_limits(data, d0)
                    elif kind == 3:
                        p, _ = skip_valtype(data, d0)
                        p += 1
                    elif kind == 4:
                        feats.add("exceptions")
                        _, p = leb(data, d0 + 1)
                    else:
                        feats.add("unknown_import")
                        break
                    imports.append((mod, name, kind, d0, p))
            elif sid == 4:
                cnt, p = leb(data, start)
                for _ in range(cnt):
                    if data[p] == 0x40:
                        feats.add("gc_types")  # table with init expr
                        break
                    p, _ = skip_valtype(data, p)
                    flags, p = skip_limits(data, p)
                    if flags & 4:
                        feats.add("table64")
            elif sid == 13:
                feats.add("exceptions")
    except (IndexError, ValueError):
        feats.add("unparsed")
    return imports, feats


def rewrite_spectest_memory(data, imports):
    """Bind each `spectest.memory` import to the spectest memory type (i32, 1..2 pages)."""
    for sid, start, end, hdr in sections(data):
        if sid != 2:
            continue
        cnt, p = leb(data, start)
        body = bytearray(uleb(cnt))
        cur = p
        for mod, name, kind, d0, d1 in imports:
            body += data[cur:d0]
            if kind == 2:
                body += SPECTEST_MEM
            else:
                body += data[d0:d1]
            cur = d1
        body += data[cur:end]
        return data[:hdr] + bytes([2]) + uleb(len(body)) + bytes(body) + data[end:]
    return data


def spectest_memory_ok(data, d0):
    flags = data[d0]
    if flags & 4:
        return False  # i64 import of the i32 spectest memory: unlinkable
    mn, p = leb(data, d0 + 1)
    mx = leb(data, p)[0] if flags & 1 else None
    return mn <= 1 and (mx is None or mx >= 2)


# ---------------------------------------------------------------- values

def encode_arg(a):
    t, v = a["type"], a.get("value")
    if t in ("i32", "f32"):
        return int(v) & 0xFFFFFFFF
    if t in ("i64", "f64"):
        return int(v) & 0xFFFFFFFFFFFFFFFF
    if t in ("funcref", "externref"):
        return NULL_REF if v == "null" else int(v) & 0xFFFFFFFFFFFFFFFF
    return None


def match_val(actual, e):
    t, v = e["type"], e.get("value")
    if t == "either":
        return any(match_val(actual, alt) for alt in e.get("values", []))
    if t == "i32":
        return (actual & 0xFFFFFFFF) == (int(v) & 0xFFFFFFFF)
    if t == "i64":
        return actual == (int(v) & 0xFFFFFFFFFFFFFFFF)
    if t == "f32":
        b = actual & 0xFFFFFFFF
        if v == "nan:canonical":
            return (b & 0x7FFFFFFF) == 0x7FC00000
        if v == "nan:arithmetic":
            return (b & 0x7FC00000) == 0x7FC00000
        return b == (int(v) & 0xFFFFFFFF)
    if t == "f64":
        if v == "nan:canonical":
            return (actual & 0x7FFFFFFFFFFFFFFF) == 0x7FF8000000000000
        if v == "nan:arithmetic":
            return (actual & 0x7FF8000000000000) == 0x7FF8000000000000
        return actual == (int(v) & 0xFFFFFFFFFFFFFFFF)
    if t in ("funcref", "externref"):
        if v is None:
            return actual != NULL_REF
        return actual == (NULL_REF if v == "null" else int(v) & 0xFFFFFFFFFFFFFFFF)
    return False


def supported_expected(e):
    if e["type"] == "either":
        return all(supported_expected(x) for x in e.get("values", []))
    return e["type"] in ("i32", "i64", "f32", "f64", "funcref", "externref")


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

KINDS = ("assert_return", "assert_trap", "assert_exhaustion", "assert_invalid", "assert_malformed",
         "assert_uninstantiable", "assert_unlinkable", "assert_exception", "action")


def run_wast(path, work, driver):
    base = os.path.basename(path)
    js = os.path.join(work, base + ".json")
    r = subprocess.run([WAST2JSON, *WAST_FEATURES, path, "-o", js], capture_output=True, text=True)
    res = {"file": base, "counts": Counter(), "reasons": Counter(), "fail_samples": [], "diffs": 0,
           "native_calls": 0, "calls": 0, "modules": 0, "modules_jit": 0}
    if r.returncode != 0:
        res["wast2json_error"] = (r.stderr.strip().splitlines() or ["?"])[0]
        return res
    script = json.load(open(js))
    slots = {}          # module key -> state dict
    names = {}          # wast module name -> key
    registered = {}     # `register ... as` name -> module key
    current = None
    next_slot = 0

    def bucket(kind, outcome, reason, detail=None, feats=()):
        oos = sorted(f for f in feats if f in ("table64", "gc_types", "exceptions", "v128", "unparsed"))
        if outcome == "fail" and oos:
            outcome = f"fail_out_of_scope:{oos[0]}"
        res["counts"][(kind, outcome)] += 1
        res["reasons"][(kind, outcome, reason)] += 1
        if outcome == "fail" and len(res["fail_samples"]) < 30:
            res["fail_samples"].append({"kind": kind, "reason": reason, "detail": detail})

    def load(cmd):
        nonlocal next_slot, current
        wf = os.path.join(work, cmd["filename"])
        data = open(wf, "rb").read()
        imports, feats = analyze(data)
        st = {"file": cmd["filename"], "feats": feats, "ok": False}
        for mod, name, kind, d0, _ in imports:
            if mod != "spectest":
                st["skip"] = "cross_module_import"
                # The skipped importer could have written the exporter's memory / table / globals
                # (active segments, start function): later results of the exporter are not scorable.
                for m, _, _, _, _ in imports:
                    exporter = slots.get(registered.get(m))
                    if exporter is not None:
                        exporter["tainted"] = True
                break
            if kind in (1, 3, 4):
                st["skip"] = "unsupported_import:" + {1: "table", 3: "global", 4: "tag"}[kind]
                break
            if kind == 2 and not spectest_memory_ok(data, d0):
                st["skip"] = "unlinkable_spectest_memory"
                break
        if "skip" not in st:
            if any(k == 2 for _, _, k, _, _ in imports):
                data = rewrite_spectest_memory(data, imports)
                wf = wf + ".bound.wasm"
                open(wf, "wb").write(data)
                st["spectest_memory"] = True
            slot = next_slot
            next_slot = (next_slot + 1) % 16
            for k in [k for k, v in slots.items() if v.get("slot") == slot]:
                slots[k]["evicted"] = True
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
        if "name" in cmd:
            names[cmd["name"]] = key
        return st

    def module_state(action):
        key = names.get(action["module"]) if action.get("module") else current
        return slots.get(key) if key else None

    def invoke(kind, cmd, expected=None):
        act = cmd["action"]
        if act["type"] != "invoke":
            bucket(kind, "skip", "action_" + act["type"])
            return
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
        if st.get("tainted"):
            bucket(kind, "skip", "cross_module_state")
            return
        feats = st["feats"]
        if not st["ok"]:
            bucket(kind, "fail", f"module_load_failed({st['load_rc']})", st["file"], feats)
            return
        args = [encode_arg(a) for a in act.get("args", [])]
        if any(a is None for a in args):
            bucket(kind, "skip", "arg_type_unsupported(v128/ref)")
            return
        if expected is not None and not all(supported_expected(e) for alt in expected for e in alt):
            bucket(kind, "skip", "result_type_unsupported(v128/ref)")
            return
        name = act["field"].encode("utf-8").hex() or "-"
        out, err = driver.send(f"CALL {st['slot']} {name} {len(args)} " + " ".join(map(str, args)))
        if err:
            bucket(kind, "fail", err, act["field"], feats)
            for v in slots.values():
                v["evicted"] = True
            return
        si, sj, native, ni = int(out[1]), int(out[2]), int(out[3]), int(out[4])
        ri = [] if out[5] == "-" else [int(x) for x in out[5].split(",")]
        rj = [] if out[7] == "-" else [int(x) for x in out[7].split(",")]
        res["calls"] += 1
        res["native_calls"] += native
        if kind == "action":
            res["counts"][("action", "executed")] += 1
            return
        if kind == "assert_return":
            def ok(rc, r):
                return rc == 0 and any(len(r) == len(alt) and all(match_val(a, e) for a, e in zip(r, alt))
                                       for alt in expected)
            ok_i, ok_j = ok(si, ri), ok(sj, rj)
        elif kind == "assert_trap":
            ok_i, ok_j = si in TRAPS, sj in TRAPS
        else:
            ok_i, ok_j = si in EXHAUSTION, sj in EXHAUSTION
        if ok_i != ok_j or si != sj or (si == 0 and ri != rj and not (ok_i and ok_j)):
            res["diffs"] += 1
        if ok_i and ok_j:
            bucket(kind, "pass", "ok")
        else:
            why = "wrong_result" if si == 0 and sj == 0 else f"status(i={rcn(si)},j={rcn(sj)})"
            bucket(kind, "fail", why, {"line": cmd.get("line"), "field": act["field"], "args": args,
                                       "expected": expected, "interp": [si, ri], "jit": [sj, rj],
                                       "native": native, "text": cmd.get("text")}, feats)

    for cmd in script["commands"]:
        t = cmd["type"]
        if t == "module":
            if cmd.get("module_type", "binary") != "binary":
                res["counts"][("module", "skip")] += 1
                res["reasons"][("module", "skip", "text_format")] += 1
                continue
            load(cmd)
        elif t == "register":
            registered[cmd.get("as")] = names.get(cmd["name"]) if cmd.get("name") else current
        elif t == "action":
            invoke("action", cmd)
        elif t == "assert_return":
            # `expected` is one result vector; wast2json writes `(either ...)` as a list of alternatives
            alts = [[e] for e in cmd["either"]] if "either" in cmd else [cmd.get("expected", [])]
            invoke(t, cmd, alts)
        elif t in ("assert_trap", "assert_exhaustion"):
            if "filename" in cmd:  # assert_trap on a module: instantiation traps
                t = "assert_uninstantiable"
            else:
                invoke(t, cmd)
                continue
        if t in ("assert_invalid", "assert_malformed"):
            if cmd.get("module_type", "binary") != "binary":
                bucket(t, "skip", "text_format")
                continue
            wf = os.path.join(work, cmd["filename"])
            _, feats = analyze(open(wf, "rb").read())
            out, err = driver.send(f"VALIDATE {wf}")
            if err:
                bucket(t, "fail", err, cmd["filename"], feats)
            elif int(out[1]) != 0:
                bucket(t, "pass", "rejected")
            else:
                bucket(t, "fail", f"accepted({cmd.get('text', '')})", {"line": cmd.get("line"),
                                                                       "file": cmd["filename"]}, feats)
        elif t == "assert_uninstantiable":
            if cmd.get("module_type", "binary") != "binary":
                bucket(t, "skip", "text_format")
                continue
            st = load(cmd)
            if "skip" in st:
                bucket(t, "skip", st["skip"])
            elif isinstance(st.get("load_rc"), tuple) and st["load_rc"][0] in TRAPS and st["load_rc"][1] in TRAPS:
                bucket(t, "pass", "trapped")
            else:
                bucket(t, "fail", f"load_rc={st.get('load_rc')}", cmd.get("text"), st["feats"])
        elif t in ("assert_unlinkable", "assert_exception"):
            bucket(t, "skip", "linking" if t == "assert_unlinkable" else "exceptions")
    return res


# ---------------------------------------------------------------- suites & receipts

def build_driver(out):
    objs = [os.path.join(REPO, "out/jit", o) for o in ("cw_interp.o", "cw_jit.o", "jit_host.o", "jit_cache.o")]
    missing = [o for o in objs if not os.path.exists(o)]
    if missing:
        sys.exit(f"run_wasm3_spec: missing {missing}; run tools/build_jit_bin.sh first")
    cmd = ["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I" + os.path.join(REPO, "out/jit"),
           "-I" + os.path.join(REPO, "jit"), os.path.join(REPO, "tests/conformance/spec_driver.c")] + objs + ["-o", out]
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
        if k in ("action", "module"):
            continue
        agg["fail_out_of_scope" if o.startswith("fail_out_of_scope") else o] += n
    return agg


def sh(*c):
    try:
        return subprocess.run(list(c), capture_output=True, text=True).stdout.strip()
    except OSError:
        return "?"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--spec-dir", default=DEFAULT_SPEC, help="WebAssembly/spec test/core directory")
    ap.add_argument("--suites", default="multi-memory,memory64,core")
    ap.add_argument("--gate", default="multi-memory,memory64")
    ap.add_argument("--driver", default=os.path.join(REPO, "out/spec_driver"))
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--only", default="", help="substring filter on .wast file names")
    ap.add_argument("--json", default=os.path.join(REPO, "out/spec/wasm3_spec.json"))
    ap.add_argument("--md", default=os.path.join(REPO, "out/spec/wasm3_spec.md"))
    args = ap.parse_args()
    if not os.path.isdir(args.spec_dir):
        sys.exit(f"run_wasm3_spec: no spec checkout at {args.spec_dir} "
                 "(git clone https://github.com/WebAssembly/spec and pass --spec-dir spec/test/core)")
    if not args.no_build:
        build_driver(args.driver)
    spec_root = os.path.abspath(os.path.join(args.spec_dir, "../.."))
    meta = {
        "date": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
        "clever_wasm_commit": sh("git", "-C", REPO, "rev-parse", "--short=12", "HEAD"),
        "clever_wasm_dirty": bool(sh("git", "-C", REPO, "status", "--porcelain", "--untracked-files=no")),
        "spec_dir": os.path.abspath(args.spec_dir),
        "spec_commit": sh("git", "-C", spec_root, "log", "-1", "--format=%h %s"),
        "wast2json": sh(WAST2JSON, "--version"),
    }
    suites = []
    driver = Driver(args.driver)
    t0 = time.time()
    with tempfile.TemporaryDirectory(prefix="cw_wasm3_spec_") as tmp:
        for suite in [s for s in args.suites.split(",") if s]:
            d = args.spec_dir if suite == "core" else os.path.join(args.spec_dir, suite)
            files = []
            for p in sorted(glob.glob(os.path.join(d, "*.wast"))):
                if args.only and args.only not in os.path.basename(p):
                    continue
                work = os.path.join(tmp, suite, os.path.basename(p)[:-5])
                os.makedirs(work, exist_ok=True)
                files.append(run_wast(p, work, driver))
            tot, reasons = summarize(files)
            suites.append({"suite": suite, "dir": d, "files": files, "totals": tot, "reasons": reasons,
                           "outcomes": outcome_totals(tot), "diffs": sum(f["diffs"] for f in files),
                           "calls": sum(f["calls"] for f in files),
                           "native_calls": sum(f["native_calls"] for f in files),
                           "modules": sum(f["modules"] for f in files),
                           "modules_jit": sum(f["modules_jit"] for f in files),
                           "wast2json_errors": {f["file"]: f["wast2json_error"] for f in files if "wast2json_error" in f}})
    driver.close()
    meta["seconds"] = round(time.time() - t0, 1)

    # ---- report
    lines = ["# clever-wasm official spec conformance (Wasm 2.0 + multi-memory + memory64)", ""]
    for k, v in meta.items():
        lines.append(f"- **{k}**: `{v}`")
    lines += ["", "| Suite | .wast | pass | fail (in scope) | fail (out-of-scope proposal) | skip | interp≠JIT | calls (native) | modules (JIT-compiled) |",
              "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    gate_ok = True
    for s in suites:
        o = s["outcomes"]
        lines.append(f"| `{s['suite']}` | {len(s['files'])} | {o['pass']} | {o['fail']} | {o['fail_out_of_scope']} | "
                     f"{o['skip']} | {s['diffs']} | {s['calls']} ({s['native_calls']}) | {s['modules']} ({s['modules_jit']}) |")
        if s["suite"] in args.gate.split(",") and (o["fail"] or s["diffs"]):
            gate_ok = False
    for s in suites:
        lines += ["", f"## `{s['suite']}` by assertion kind", "",
                  "| kind | pass | fail | fail (out of scope) | skip |", "|---|---:|---:|---:|---:|"]
        for k in KINDS[:-1]:
            row = Counter()
            for (kk, o), n in s["totals"].items():
                if kk == k:
                    row["fail_out_of_scope" if o.startswith("fail_out_of_scope") else o] += n
            if sum(row.values()):
                lines.append(f"| {k} | {row['pass']} | {row['fail']} | {row['fail_out_of_scope']} | {row['skip']} |")
        other = [(key, n) for key, n in s["reasons"].items() if key[1] != "pass"]
        if other:
            lines += ["", "| kind | outcome | reason | count |", "|---|---|---|---:|"]
            for (k, o, r), n in sorted(other, key=lambda x: (-x[1], x[0])):
                lines.append(f"| {k} | {o} | `{r}` | {n} |")
        if s["wast2json_errors"]:
            lines += ["", "wast2json could not convert (not scored): " +
                      ", ".join(f"`{f}`" for f in sorted(s["wast2json_errors"]))]
        bad = [f for f in s["files"] if any(o == "fail" for (_, o) in f["counts"])]
        if bad:
            lines += ["", "In-scope failing files: " + ", ".join(
                f"`{f['file']}` ({sum(n for (_, o), n in f['counts'].items() if o == 'fail')})" for f in bad)]
    lines += ["", f"**Gate ({args.gate})**: {'PASS' if gate_ok else 'FAIL'} — 0 in-scope failures and 0 interpreter/JIT disagreements required."]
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
            "wast2json_errors": s["wast2json_errors"],
            "files": [{"file": f["file"], "counts": jsonable(f["counts"]), "diffs": f["diffs"],
                       "fail_samples": f["fail_samples"], **({"wast2json_error": f["wast2json_error"]}
                                                            if "wast2json_error" in f else {})} for f in s["files"]]})
    json.dump(out, open(args.json, "w"), indent=1)
    return 0 if gate_ok else 1


if __name__ == "__main__":
    sys.exit(main())
