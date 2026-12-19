#!/usr/bin/env python3
"""Fixed modules that once gave a wrong answer, through the wasm.fyi adapter: JIT and interpreter.

usage: run_regressions.py [--adapter PATH] [--jobs N] [NAME...]
       run_regressions.py --update [NAME...]     re-record the expected values from V8 (node)

tests/conformance/regressions/cases.json lists the modules of that directory with a sequence of calls on
one instance and the expected results. The values come from V8, never from clever-wasm. A NaN whose bits
depend on the host has one expected value per architecture ({"arm64": .., "x86_64": ..}), recorded from
Wasmtime. The adapter compiles on one thread, as wasm.fyi does. Needs no Wasm tools, so the same command
runs on every host the adapter builds on (adapters/wasm-fyi/build.sh).

Exit status: 0 iff every call of every module agrees on both tiers.
"""
import argparse
import concurrent.futures
import json
import os
import pathlib
import platform
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
DIR = ROOT / "tests/conformance/regressions"
ARCH = {"aarch64": "arm64", "arm64": "arm64", "x86_64": "x86_64", "AMD64": "x86_64"}[platform.machine()]
V8 = r"""
const fs = require('fs'), cases = JSON.parse(fs.readFileSync(0)), out = {};
const sig = (b) => {  // export name -> parameter types, read from the binary: V8 has no reflection by default
  let p = 8; const leb = () => { let v = 0n, s = 0n, c; do { c = b[p++]; v |= BigInt(c & 127) << s; s += 7n } while (c & 128); return Number(v) };
  const types = [], funcs = [], ex = {};
  while (p < b.length) {
    const id = b[p++], size = leb(), end = p + size;
    if (id == 1) for (let n = leb(); n--;) { p++; const a = []; for (let k = leb(); k--;) a.push(b[p++]); types.push(a); for (let k = leb(); k--;) p++ }
    else if (id == 3) for (let n = leb(); n--;) funcs.push(leb());
    else if (id == 7) for (let n = leb(); n--;) { const l = leb(), s = Buffer.from(b.slice(p, p + l)).toString(); p += l; const k = b[p++], x = leb(); if (!k) ex[s] = types[funcs[x]] }
    p = end }
  return ex };
for (const c of cases) {
  const b = fs.readFileSync(c.path), ps = sig(b), e = new WebAssembly.Instance(new WebAssembly.Module(b)).exports;
  out[c.module] = c.calls.map(([name, args]) => {
    const a = args.map((x, i) => ps[name][i] == 0x7e ? BigInt(x) : Number(x));
    try { const r = e[name](...a); return r === undefined ? [] : [typeof r == 'bigint' ? BigInt.asUintN(64, r).toString() : (r >>> 0).toString()] }
    catch (x) { return 'trap' } }) }
console.log(JSON.stringify(out));
"""


def run(adapter, backend, case):
    reqs = [{"op": "compile", "path": str(DIR / case["module"])},
            {"op": "instantiate", "module_id": "m1", "imports": "none"}]
    reqs += [{"op": "call", "instance_id": "i1", "export": c[0], "args": c[1], "samples": 1} for c in case["calls"]]
    reqs.append({"op": "quit"})
    try:
        p = subprocess.run([adapter, f"--backend={backend}"], input="".join(json.dumps(r) + "\n" for r in reqs),
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return [f"{backend}: timeout"]
    out = [json.loads(line) for line in p.stdout.splitlines()]
    bad = [f"{backend}: {r['op']}: {o.get('error')}" for r, o in zip(reqs[:2], out) if not o.get("ok")]
    if bad:
        return bad
    if backend == "jit" and not out[0].get("tier", "").startswith("jit"):
        bad.append(f"{backend}: compiled to tier {out[0].get('tier')}")
    for (name, args, want), o in zip(case["calls"], out[2:]):
        want = want[ARCH] if isinstance(want, dict) else want
        got = o.get("results") if o.get("ok") else "trap" if o.get("status") == "trap" else f"{o.get('status')}: {o.get('error')}"
        if got != want:
            bad.append(f"{backend}: {name}({', '.join(map(str, args))}) = {got}, expected {want}")
    if p.returncode or len(out) != len(reqs):
        bad.append(f"{backend}: adapter exited with {p.returncode} after {len(out)} of {len(reqs)} replies")
    return bad


def update(cases):
    todo = [dict(c, path=str(DIR / c["module"]), calls=[x[:2] for x in c["calls"]]) for c in cases]
    res = json.loads(subprocess.run(["node", "-e", V8], input=json.dumps(todo), capture_output=True, text=True, check=True).stdout)
    for c in cases:
        c["calls"] = [[n, a, old[0] if old and isinstance(old[0], dict) else r]
                      for (n, a, *old), r in zip(c["calls"], res[c["module"]])]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--adapter", default=os.environ.get("AD") or str(ROOT / "adapters/wasm-fyi/bin/wasmfyi-clever-wasm"))
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--update", action="store_true")
    ap.add_argument("names", nargs="*")
    o = ap.parse_args()
    path = DIR / "cases.json"
    every = json.loads(path.read_text())
    cases = [c for c in every if not o.names or any(n in c["module"] for n in o.names)]
    if o.update:
        update(cases)
        body = ",\n".join(' {"module": %s, "about": %s, "calls": [\n%s]}' % (
            json.dumps(c["module"]), json.dumps(c["about"]), ",\n".join("  " + json.dumps(x) for x in c["calls"])) for c in every)
        path.write_text("[\n" + body + "\n]\n")
        return 0
    failed = calls = 0
    with concurrent.futures.ThreadPoolExecutor(o.jobs) as pool:
        for c, bad in zip(cases, pool.map(lambda c: run(o.adapter, "jit", c) + run(o.adapter, "interp", c), cases)):
            calls += 2 * len(c["calls"])
            failed += bool(bad)
            for b in bad[:6]:
                print(f"FAIL {c['module']}: {b}" + (f" (+{len(bad) - 6} more)" if b is bad[min(5, len(bad) - 1)] and len(bad) > 6 else ""))
    print(f"run_regressions: {len(cases)} modules, {calls} calls on two tiers, {failed} modules failed ({ARCH})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
