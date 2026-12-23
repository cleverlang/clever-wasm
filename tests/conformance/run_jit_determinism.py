#!/usr/bin/env python3
"""Compile modules again and again with 1, 4 and 8 threads: the set of native functions and the code of
each must never change (jit_determinism.c compares them, docs/DETERMINISTIC_JIT.md explains why).

    run_jit_determinism.py [--reps N] [--bin out/jit_determinism] [--no-corpora] [MODULE_OR_DIR...]

Always: three call webs (callweb_gen.py), the recorded regressions, and large functions (giant_gen.py) whole
and cut into regions (CW_JIT_REGIONS), ten times with each thread count. The last need wasm-tools.
Also, N times (default 10): the modules given, or else those of $CW_DETERMINISM_CORPORA (directories,
separated by colons; by default the wasm.fyi workloads and the NetWasm modules, where they exist).
Exit status: 0 iff no module differs, and each one loads and compiles."""
import argparse
import os
import pathlib
import random
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import callweb_gen  # noqa: E402
import giant_gen  # noqa: E402

CORPORA = f"{pathlib.Path.home()}/projects/clever/wasm-fyi-bench/corpora/workloads:/private/tmp/cw-netwasm/bins"


def modules(path):
    path = pathlib.Path(path)
    if path.is_file():
        return [str(path)]
    core = [p for p in path.rglob("*.wasm") if p.name.endswith((".p1.wasm", "out.wasm"))]  # not the components
    return sorted(str(p) for p in core if "vendor" not in p.parts)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=10)
    ap.add_argument("--bin", default=str(ROOT / "out/jit_determinism"))
    ap.add_argument("--no-corpora", action="store_true")
    ap.add_argument("modules", nargs="*")
    a = ap.parse_args()
    dirs = a.modules or ([] if a.no_corpora else os.environ.get("CW_DETERMINISM_CORPORA", CORPORA).split(":"))
    extra = [m for d in dirs if d and os.path.exists(d) for m in modules(d)]
    with tempfile.TemporaryDirectory() as tmp:
        webs = []
        for seed in (1, 2, 3):
            wat, wasm = f"{tmp}/callweb{seed}.wat", f"{tmp}/callweb{seed}.wasm"
            pathlib.Path(wat).write_text(callweb_gen.module(random.Random(seed), 1200))
            subprocess.run(["wat2wasm", wat, "-o", wasm], check=True)
            webs.append(wasm)
        large, tools = [], os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools")
        for kind in giant_gen.KINDS if tools else ():
            wat, wasm = f"{tmp}/{kind}.wat", f"{tmp}/{kind}.wasm"
            pathlib.Path(wat).write_text(giant_gen.KINDS[kind](random.Random(f"determinism/{kind}"), 0.05))
            subprocess.run([tools, "parse", wat, "-o", wasm], check=True)
            large.append(wasm)
        runs = [("call webs", ["--reps", "10"], webs, {}),
                ("regressions", ["--reps", "10", "--force"], sorted(map(str, (HERE / "regressions").glob("*.wasm"))), {}),
                *((f"large functions, regions={n}", ["--reps", "10", "--force"], large, {"CW_JIT_REGIONS": n}) for n in ("0", "40")),
                ("corpora", ["--reps", str(a.reps)], extra, {})]
        bad = 0
        for name, flags, files, env in runs:
            if not files:
                print(f"determinism, {name}: none found, skipped")
                continue
            p = subprocess.run([a.bin, *flags, *files], capture_output=True, text=True, env=dict(os.environ, **env))
            bad |= p.returncode
            if p.returncode:
                print(p.stdout + p.stderr, end="")
            tail = p.stdout.strip().splitlines()[-1].removeprefix("jit_determinism: ") if p.stdout else "no output"
            print(f"determinism, {name}: {tail}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
