#!/usr/bin/env python3
"""Real programs, unseen shapes: wasm.fyi workloads diversified with new oscorp seeds, against their oracle.

    tests/conformance/run_oscorp_seeds.py --corpora DIR --oscorp BIN [--seeds 1-40] [--levels balanced,aggressive]
                                          [--modes serial,parallel,lazy] [--jobs N] [--keep DIR] [--base]

The wasm.fyi blind corpus (scorp) is unseen programs passed through oscorp, the seeded diversifier
that permutes locals and functions, inverts branches, splits live ranges, re-associates and
reschedules. For every seed and level, this diversifies the corpus at DIR (a wasm.fyi `corpora/`
directory with manifest.json) and runs each workload in out/oracle_run (tests/conformance/oracle_run.c)
in each compilation mode, calling its export twice on one instance as the wasm.fyi adapter does. Every
result must equal the manifest's oracle value (the native C reference). --base adds the undiversified
corpus. Exit status 0 iff every run matches.
"""
import argparse
import collections
import concurrent.futures
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
MODES = {
    "serial": {"CW_JIT_THREADS": "1"},
    "parallel": {"CW_JIT_THREADS": "8", "CW_JIT_FORCE_THREADS": "1"},
    "lazy": {"CW_JIT_LAZY": "1", "CW_JIT_THREADS": "1"},
}


def build():
    exe = ROOT / "out/oracle_run"
    src = ROOT / "tests/conformance/oracle_run.c"
    objs = [ROOT / f"out/jit/{o}.o" for o in ("jit_host", "jit_cache", "cw_interp", "cw_jit")]
    if not exe.exists() or any(x.stat().st_mtime > exe.stat().st_mtime for x in [src, *objs]):
        subprocess.run(["clang", "-std=c11", "-O2", "-mcpu=native", "-Ijit", "-Iout/jit", "-Wall", "-Wextra", str(src),
                        *map(str, objs), "-lpthread", "-lm", "-o", str(exe)], cwd=ROOT, check=True)
    return exe


def run_one(exe, wasm, export, args, expected, mode, timeout):
    env = dict(os.environ, **MODES[mode])
    try:
        p = subprocess.run([str(exe), str(wasm), export, "2", *map(str, args)], capture_output=True, text=True,
                           timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return "timeout", ""
    if p.returncode:
        return f"crash:{p.returncode}", p.stderr[-500:]
    lines = p.stdout.split("\n")
    rs = [l.split() for l in lines if l.startswith("R ")]
    if len(rs) != 2:
        return "setup", p.stdout[-300:]
    for r in rs:
        if r[1] != "0" or r[3:] != expected:
            return "wrong", p.stdout.strip()
    return "ok", rs[0][2]


def diversify(oscorp, corpora, seed, level, out):
    p = subprocess.run([oscorp, "--batch-manifest", str(corpora / "manifest.json"), "--out-dir", str(out), "--seed",
                        str(seed), "--level", level], capture_output=True, text=True)
    if p.returncode:
        raise RuntimeError(f"oscorp seed {seed} level {level} failed:\n{p.stderr[-2000:]}")


def workloads(corpora):
    m = json.loads((corpora / "manifest.json").read_text())
    for w in m["workloads"]:
        if w.get("imports") not in (None, "none", "host_bench") or w.get("abi", "core") != "core":
            continue
        wasm = corpora / "workloads" / w["id"] / "out.wasm"
        if not wasm.exists():
            wasm = corpora / w["id"] / "out.wasm"
        if wasm.exists():
            yield w["id"], wasm, w["export"], w["args"], [str(x) for x in w["expected"]]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--corpora", required=True)
    ap.add_argument("--oscorp", required=True)
    ap.add_argument("--seeds", default="1-20")
    ap.add_argument("--levels", default="balanced,aggressive")
    ap.add_argument("--modes", default="serial,parallel,lazy")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--base", action="store_true")
    ap.add_argument("--keep", default=str(ROOT / "out/oscorp-findings"))
    ap.add_argument("--tmp")
    opts = ap.parse_args()
    lo, _, hi = opts.seeds.partition("-")
    seeds = list(range(int(lo), int(hi or lo) + 1))
    corpora = pathlib.Path(opts.corpora).resolve()
    exe = build()
    modes = opts.modes.split(",")
    total, bad, t0 = collections.Counter(), [], time.time()
    with tempfile.TemporaryDirectory(prefix="oscorp-", dir=opts.tmp) as td:
        sets = [("base", corpora)] if opts.base else []
        for seed in seeds:
            for level in opts.levels.split(","):
                out = pathlib.Path(td) / f"{level}-{seed}"
                diversify(opts.oscorp, corpora, seed, level, out)
                sets.append((f"{level}-{seed}", out))
        with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
            jobs = {}
            for tag, d in sets:
                for wid, wasm, export, args, expected in workloads(d):
                    for mode in modes:
                        jobs[pool.submit(run_one, exe, wasm, export, args, expected, mode, opts.timeout)] = (tag, wid, wasm, mode)
            for k, job in enumerate(concurrent.futures.as_completed(jobs), 1):
                tag, wid, wasm, mode = jobs[job]
                verdict, detail = job.result()
                total[verdict.split(":")[0]] += 1
                total[f"{mode}:{verdict.split(':')[0]}"] += 1
                if verdict != "ok":
                    bad.append({"set": tag, "workload": wid, "mode": mode, "verdict": verdict, "detail": detail[:400]})
                    keep = pathlib.Path(opts.keep)
                    keep.mkdir(parents=True, exist_ok=True)
                    shutil.copy(wasm, keep / f"{tag}--{wid.replace('/', '__')}.wasm")
                    print("FAIL", json.dumps(bad[-1]), flush=True)
                if k % 500 == 0:
                    print(f"{k}/{len(jobs)} runs, {len(bad)} failures, {time.time() - t0:.0f}s", flush=True)
    print(json.dumps(dict(sorted(total.items())), indent=1))
    print(f"run_oscorp_seeds: {len(sets)} corpora x {len(modes)} modes, {sum(total[v] for v in ('ok',))} ok, {len(bad)} failures")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
