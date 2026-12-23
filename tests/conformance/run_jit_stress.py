#!/usr/bin/env python3
"""High-pressure differential stress: the ARM64 JIT against the verified interpreter, in three modes.

    tests/conformance/run_jit_stress.py [--gens stress,ttf,smith] [--count 2000] [--seed S] [--start 0]
                                        [--modes serial,parallel,lazy] [--jobs N] [--keep DIR] [--json F]
    tests/conformance/run_jit_stress.py --repro FILE.wasm [--modes ...]   rerun one module

Generators (module i is a pure function of --seed and i):
  cloop   tests/conformance/cloop_gen.py: random C loop kernels (maps, reductions, memcpy / memset
          idioms with overlap, recurrences, stencils, nests, searches, switch, ARX rounds with 8..24
          live words, noinline calls) compiled to Wasm 1.0 by zig cc or clang at -O1..-O3 / -Os
  expr    tests/conformance/expr_gen.py: expression trees dense in foldable shapes (sign-extension
          shift pairs feeding compares, bit fields, conditions as integers, selects), and
          floating-point trees with NaN operands of every sign and kind
  stress  tests/conformance/stress_gen.py: 20..40 live i32/i64/f32/f64 locals across 1..4 nested
          counted loops, swap / rotate cycles, diamonds, br_table, multi-value blocks and calls,
          direct / indirect / tail calls, every load / store width, memory.fill / copy / grow, globals;
          a quarter of the modules also keep v128 values live
  ttf     binaryen `wasm-opt -ttf` (MVP + multi-value + bulk memory + sign-ext + sat conversions)
  smith   `wasm-tools smith` with the mvp / imports profiles of tools/wasm_smith_fuzz.py

Every module runs through tests/fuzz/smith_diff.c once per mode, each call on two fresh instances:
  serial    CW_JIT_THREADS=1                 (the wasm.fyi configuration)
  parallel  CW_JIT_THREADS=8 CW_JIT_FORCE_THREADS=1
  lazy      CW_JIT_LAZY=1 CW_JIT_THREADS=1   (functions compiled at their first call)
  fast      CW_JIT_THREADS=1, the JIT called through cw_jit_prepare + cw_jit_call_fn three times per
            instance, as the wasm.fyi adapter does (the only path that enters pure leaves directly)
Status, results, linear memory, memory size and globals must be bit-identical with the
interpreter. Exit status 0 iff there are 0 disagreements and 0 crashes. Failing modules are copied to
--keep (default out/stress/findings).
"""
import argparse
import collections
import concurrent.futures
import json
import os
import pathlib
import random
import shutil
import subprocess
import sys
import tempfile
import time
import types

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools"))
import cloop_gen  # noqa: E402
import expr_gen  # noqa: E402
import stress_gen  # noqa: E402
import wasm_smith_fuzz as wsf  # noqa: E402

MODES = {
    "serial": {"CW_JIT_THREADS": "1"},
    "parallel": {"CW_JIT_THREADS": "8", "CW_JIT_FORCE_THREADS": "1"},
    "lazy": {"CW_JIT_LAZY": "1", "CW_JIT_THREADS": "1"},
    # the wasm.fyi adapter's call path: cw_jit_prepare + cw_jit_call_fn, 3 calls per instance
    "fast": {"CW_JIT_THREADS": "1", "CW_DIFF_FAST": "1", "CW_DIFF_REPEAT": "3"},
}
TTF_FLAGS = ["--mvp-features", "--enable-multivalue", "--enable-bulk-memory", "--enable-sign-ext",
             "--enable-nontrapping-float-to-int", "--enable-mutable-globals"]
CALLS_PER_EXPORT = 4
CLOOP_FLAGS = ["-mcpu=mvp", "-nostdlib", "-Wl,--no-entry", "-Wl,--export=run", "-Wno-everything"]
CLOOP_CC = [["zig", "cc", "-target", "wasm32-freestanding", *CLOOP_FLAGS],
            ["/opt/homebrew/opt/llvm/bin/clang", "--target=wasm32", "-fno-builtin", *CLOOP_FLAGS]]
CLOOP_N = [0, 1, 2, 3, 7, 8, 15, 16, 17, 31, 33, 64, 100, 255, 256, 999, 1000, 1023, 4096, 5000, -1]


def gen_module(opts, i, path, tmp):
    """Write module i to `path`; returns the generator name or None."""
    rng = wsf.rng_for(opts.seed, i, "gen")
    gen = rng.choice(opts.gens)
    if gen == "stress":
        so = stress_gen.Options(simd=rng.random() < 0.25, tail=rng.random() < 0.3, pure=rng.random() < 0.2,
                                max_loops=rng.choice([2, 3, 4]), min_locals=rng.choice([12, 20, 28]),
                                max_locals=rng.choice([24, 32, 40]), stmts=rng.choice([8, 14, 20]))
        if rng.random() < opts.huge:
            # functions past the allocator's size thresholds: hundreds of blocks, 60..160 locals
            so.min_locals, so.max_locals = rng.choice([(60, 100), (100, 160)])
            so.stmts, so.loop_stmts, so.depth = rng.choice([40, 80, 140]), rng.choice([8, 16]), 5
            so.exports, so.helpers = 1, 2
        wat, _ = stress_gen.module(rng, so)
        src = path.with_suffix(".wat")
        src.write_text(wat)
        p = subprocess.run(["wat2wasm", "--enable-all", str(src), "-o", str(path)], capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError(f"stress_gen produced invalid WAT (seed {opts.seed}, index {i}):\n{p.stderr[:3000]}")
    elif gen == "expr":
        src = path.with_suffix(".wat")
        src.write_text(expr_gen.module(rng))
        p = subprocess.run(["wat2wasm", str(src), "-o", str(path)], capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError(f"expr_gen produced invalid WAT (seed {opts.seed}, index {i}):\n{p.stderr[:3000]}")
    elif gen == "cloop":
        src = path.with_suffix(".c")
        src.write_text(cloop_gen.program(rng))
        level = rng.choice(["-O1", "-O2", "-O2", "-O3", "-O3", "-Os"])
        cc = rng.choice([c for c in CLOOP_CC if shutil.which(c[0])])
        p = subprocess.run([*cc, level, str(src), "-o", str(path)], capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError(f"cloop_gen produced C that does not compile (seed {opts.seed}, index {i}):\n{p.stderr[:3000]}")
    elif gen == "ttf":
        seed = path.with_suffix(".bin")
        seed.write_bytes(rng.randbytes(rng.choice([2048, 8192, 32768])))
        p = subprocess.run(["wasm-opt", str(seed), "-ttf", *TTF_FLAGS, "-o", str(path)], capture_output=True)
        if p.returncode:
            return None
    else:
        so = types.SimpleNamespace(seed=opts.seed, wasm_tools=opts.wasm_tools, raw_nans=False)
        wsf_profile = rng.choice(["mvp", "mvp", "imports"])
        if not wsf.smith(so, i, wsf_profile, path, tmp):
            return None
    return gen


def plan_for(opts, i, path):
    data = path.read_bytes()
    funcs, heaps, imports, mems, globs, exports = wsf.describe(data)
    rng = wsf.rng_for(opts.seed, i, "args")
    plan = [f"M {i} {path}"]
    for k, (_, _, p, r) in enumerate(imports):
        plan.append(f"I {k} {p}:{r}")
    calls = 0
    for name, kind, x in exports:
        if kind != 0:
            continue
        params, results = funcs[x]
        if any(t not in "ilfd" for t in params + results):
            continue
        for n in range(CALLS_PER_EXPORT):
            args = " ".join(str(wsf.arg_bits(t, rng)) for t in params)
            if name == b"run" and params == "ii":  # cloop: (seed, n)
                args = f"{rng.getrandbits(32)} {rng.choice(CLOOP_N) & 0xFFFFFFFF}"
            plan.append(f"C {i}.{name.hex()}.{n} {name.hex()} {args}".rstrip())
            calls += 1
    return plan, calls


def run_batch(opts, indices):
    c = collections.Counter()
    findings = []
    with tempfile.TemporaryDirectory(prefix="stress-", dir=opts.tmp) as d:
        tmp = pathlib.Path(d)
        (tmp / "imports.wat").write_text(wsf.IMPORT_WAT)
        plan, made = [], {}
        for i in indices:
            path = tmp / f"{i}.wasm"
            if opts.repro:
                shutil.copy(opts.repro, path)
                gen = "repro"
            else:
                gen = gen_module(opts, i, path, tmp)
            if not gen:
                c["gen_failed"] += 1
                continue
            c["modules"] += 1
            c[f"gen:{gen}"] += 1
            p, n = plan_for(opts, i, path)
            plan += p
            made[str(i)] = (gen, path)
        for mode in opts.modes:
            env = dict(os.environ, **MODES[mode])
            out, crashes = wsf.run_driver(opts.driver, plan, tmp, f"plan-{mode}", env)
            for cr in crashes:
                findings.append({"kind": "crash", "mode": mode, **cr})
            for line in out:
                if not line.startswith(("C ", "M ")):
                    continue
                ident = line.split()[1]
                f = wsf.fields(line)
                if line[0] == "M":
                    if f.get("validate") != "0":
                        c[f"validate_status:{f.get('validate')}"] += 1
                    elif f.get("load") != f.get("jit_load"):
                        findings.append({"kind": "load_disagreement", "mode": mode, "id": ident, "line": line})
                    else:
                        c[f"{mode}:natives"] += int(f.get("natives", 0))
                        c[f"{mode}:pure_leaves"] += int(f.get("pures", 0))
                        c[f"{mode}:funcs"] += int(f.get("funcs", 0))
                    continue
                if "error" in f or "load" in f or f.get("si") == "5":
                    c["calls_not_compared"] += 1
                    continue
                c["calls_compared"] += 1
                c[f"{mode}:calls"] += 1
                c[f"{mode}:native_calls"] += f.get("native") == "1"
                c["calls_trapped"] += f.get("si") != "0"
                if "DIFF" in f:
                    findings.append({"kind": "jit_vs_interpreter", "mode": mode, "id": ident, "line": line[:1500]})
        bad = {str(f.get("id") or "").split(".")[0] for f in findings}
        for k in bad:
            if k in made and opts.keep:
                gen, path = made[k]
                dest = pathlib.Path(opts.keep)
                dest.mkdir(parents=True, exist_ok=True)
                shutil.copy(path, dest / f"{opts.seed}-{k}-{gen}.wasm")
                if path.with_suffix(".wat").exists():
                    shutil.copy(path.with_suffix(".wat"), dest / f"{opts.seed}-{k}-{gen}.wat")
    return c, findings


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--gens", default="expr,stress,cloop,ttf,smith")
    ap.add_argument("--count", type=int, default=2000)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--seed", default="v11a")
    ap.add_argument("--modes", default="serial,parallel,lazy,fast")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) // 2))
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--huge", type=float, default=0.1, help="share of stress modules with very large functions")
    ap.add_argument("--keep", default=str(ROOT / "out/stress/findings"))
    ap.add_argument("--tmp")
    ap.add_argument("--json")
    ap.add_argument("--repro", help="run only this .wasm (every mode)")
    opts = ap.parse_args()
    opts.gens = opts.gens.split(",")
    opts.modes = opts.modes.split(",")
    opts.wasm_tools = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools")
    need = {"smith": opts.wasm_tools, "ttf": shutil.which("wasm-opt"),
            "cloop": any(shutil.which(c[0]) for c in CLOOP_CC)}
    for g, ok in need.items():
        if g in opts.gens and not ok:
            opts.gens.remove(g)
            print(f"run_jit_stress: the {g} generator is off (its tool is not installed)", file=sys.stderr)
    if opts.tmp:
        os.makedirs(opts.tmp, exist_ok=True)
    bo = types.SimpleNamespace(arch="arm64", planted=False, asan=False)
    wsf.build(bo)
    opts.driver = bo.driver
    if opts.repro:
        opts.count, opts.batch = 1, 1
    t0 = time.time()
    total, findings = collections.Counter(), []
    idx = list(range(opts.start, opts.start + opts.count))
    batches = [idx[k:k + opts.batch] for k in range(0, len(idx), opts.batch)]
    with concurrent.futures.ProcessPoolExecutor(opts.jobs) as pool:
        for k, job in enumerate(concurrent.futures.as_completed([pool.submit(run_batch, opts, b) for b in batches]), 1):
            c, f = job.result()
            total += c
            findings += f
            if k % 20 == 0 or k == len(batches):
                print(f"{total['modules']} modules, {total['calls_compared']} calls, {len(findings)} findings, "
                      f"{time.time() - t0:.0f}s", flush=True)
    summary = {"seed": opts.seed, "start": opts.start, "count": opts.count, "gens": opts.gens, "modes": opts.modes,
               "seconds": round(time.time() - t0), "counters": dict(sorted(total.items())), "findings": findings}
    if opts.json:
        pathlib.Path(opts.json).write_text(json.dumps(summary, indent=1) + "\n")
    print(json.dumps(summary["counters"], indent=1))
    for f in findings[:30]:
        print("FINDING", json.dumps(f)[:700])
    print(f"run_jit_stress: {total['modules']} modules, {total['calls_compared']} calls, {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
