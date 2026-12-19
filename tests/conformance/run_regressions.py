#!/usr/bin/env python3
"""Fixed modules that once gave a wrong answer, through the wasm.fyi adapter: JIT and interpreter.

usage: run_regressions.py [--adapter PATH] [--jobs N] [NAME...]
       run_regressions.py --update [NAME...]     re-record the expected values from V8 (node)
       run_regressions.py --record-nan WASMTIME  record nan_ops.wasm for this host's architecture

tests/conformance/regressions/cases.json lists the modules of that directory with a sequence of calls on
one instance and the expected results. The values come from V8, never from clever-wasm. nan_ops.wasm
(nan_gen.py) holds every float operation; the NaN bits it returns depend on the host, so nan_ops.json has
one list per architecture, recorded from Wasmtime on that architecture. limits_gen.py writes the limits_*.wasm modules.
spill_div_gen.py writes spill_div.wasm.
The adapter compiles on one thread, as wasm.fyi does. Needs no Wasm tools, so the same command runs on every host the adapter builds on (adapters/wasm-fyi/build.sh).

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
        got = o.get("results") if o.get("ok") else "trap" if "wasm trap" in o.get("error", "") else f"{o.get('status')}: {o.get('error')}"
        if got != want:
            bad.append(f"{backend}: {name}({', '.join(map(str, args))}) = {got}, expected {want}")
    if p.returncode or len(out) != len(reqs):
        bad.append(f"{backend}: adapter exited with {p.returncode} after {len(out)} of {len(reqs)} replies")
    return bad


def update(cases):
    todo = [dict(c, path=str(DIR / c["module"]), calls=[x[:2] for x in c["calls"]]) for c in cases]
    res = json.loads(subprocess.run(["node", "-e", V8], input=json.dumps(todo), capture_output=True, text=True, check=True).stdout)
    for c in cases:
        c["calls"] = [[x[0], x[1], r] for x, r in zip(c["calls"], res[c["module"]])]


def record_nan(wasmtime, jobs):
    """Every call of nan_gen.calls() in the Wasmtime binary given, as {"arm64": [..], "x86_64": [..]}."""
    import nan_gen
    path = DIR / "nan_ops.json"
    old = json.loads(path.read_text()) if path.exists() else {}
    calls = nan_gen.calls()

    def one(call):
        wide = call[0].startswith(("f64", "f32.demote", "f32x4.demote")) and "promote" not in call[0]
        bits = 64 if wide else 32
        args = [str(int(x) - (1 << bits) if int(x) >> bits - 1 else int(x)) for x in call[1]]
        p = subprocess.run([wasmtime, "run", "--invoke", call[0], str(DIR / "nan_ops.wasm"), *args],
                           capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError(f"{call}: {p.stderr}")
        return str(int(p.stdout) & (1 << 64) - 1)

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        old[ARCH] = list(pool.map(one, calls))
    path.write_text(json.dumps(old, indent=0).replace('",\n"', '", "') + "\n")


def nan_case():
    import nan_gen
    want = json.loads((DIR / "nan_ops.json").read_text())[ARCH]
    calls = nan_gen.calls()
    assert len(want) == len(calls), "nan_ops.json is stale: run --record-nan on both architectures"
    return {"module": "nan_ops.wasm", "calls": [[n, a, [w]] for (n, a), w in zip(calls, want)]}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--adapter", default=os.environ.get("AD") or str(ROOT / "adapters/wasm-fyi/bin/wasmfyi-clever-wasm"))
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--record-nan", metavar="WASMTIME")
    ap.add_argument("names", nargs="*")
    o = ap.parse_args()
    if o.record_nan:
        record_nan(o.record_nan, o.jobs)
        return 0
    path = DIR / "cases.json"
    every = json.loads(path.read_text())
    cases = [c for c in every if not o.names or any(n in c["module"] for n in o.names)]
    if o.update:
        update(cases)
        body = ",\n".join(' {"module": %s, "about": %s, "calls": [\n%s]}' % (
            json.dumps(c["module"]), json.dumps(c["about"]), ",\n".join("  " + json.dumps(x) for x in c["calls"])) for c in every)
        path.write_text("[\n" + body + "\n]\n")
        return 0
    if not o.names or "nan_ops" in o.names:
        cases.append(nan_case())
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
