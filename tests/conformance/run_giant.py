#!/usr/bin/env python3
"""Giant functions on the JIT, the verified interpreter and Wasmtime (tests/conformance/giant_gen.py).

    tests/conformance/run_giant.py [--scale 1.0] [--seed giant] [--kinds a,b] [--args 0,1,77] [--jobs 4]
                                   [--cw out/clever-wasm] [--wasmtime PATH] [--env K=V] [--json F] [FILE.wasm ...]

Every module must compile with no function left to the interpreter for its size, and `run` must give
the same result or the same trap on all three engines. FILE.wasm arguments run instead of generated
modules. Wasmtime is optional (WASMTIME or PATH). NaN bits are those of the
host's instructions in every engine, so its answers hold for one architecture.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import giant_gen  # noqa: E402

TRAPS = [("unreachable", "unreachable"), ("divide by zero", "div"), ("division by zero", "div"), ("out of bounds", "oob"),
         ("out-of-bounds", "oob"), ("overflow", "conv"), ("invalid conversion", "conv"), ("uncaught", "exn"), ("exception", "exn"),
         ("exhausted", "stack"), ("indirect call", "indirect"), ("undefined element", "indirect")]


def outcome(p):
    out = p.stdout.strip().splitlines()
    if p.returncode == 0 and out:
        return " ".join(re.sub(r":i(32|64)$", "", x) for x in out)
    err = p.stderr.lower()
    return next((f"trap {name}" for text, name in TRAPS if text in err), f"exit {p.returncode}: {p.stderr[-300:]}")


def timed(cmd, env=None):
    t = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, env=dict(os.environ, **(env or {})))
    return p, time.time() - t


def run(o, path, arg):
    row = {"module": path.stem, "arg": arg}
    env = dict(kv.split("=", 1) for kv in o.env)
    p, row["jit_s"] = timed([o.cw, "run", "--stats", "--invoke", "run", str(path), "--", str(arg)], env)
    row["jit"] = outcome(p)
    m = re.search(r"native=(\d+) inlined=(\d+) interpreted=(\d+)", p.stderr)
    row["interpreted"] = int(m.group(3)) if m else -1
    row["why"] = [line.split("] ", 1)[1].strip() for line in p.stderr.splitlines() if "] interpreted" in line or "]   func" in line]
    if not o.no_interp:
        p, row["interp_s"] = timed([o.cw, "run", "--interp", "--invoke", "run", str(path), "--", str(arg)])
        row["interp"] = outcome(p)
    known = oracle(o, path, arg)
    if known:
        row["wasmtime"], row["wasmtime_s"] = known
    row["ok"] = row["interpreted"] == 0 and len({row[k] for k in ("jit", "interp", "wasmtime") if k in row}) == 1
    return row


def oracle(o, path, arg):
    """Wasmtime's answer, from --oracle-cache when this module ran before: it takes up to a minute."""
    key = hashlib.sha256(path.read_bytes() + f"/{arg}/{platform.machine()}".encode()).hexdigest()
    cached = pathlib.Path(o.oracle_cache) / key if o.oracle_cache else None
    if cached and cached.exists():
        return tuple(json.loads(cached.read_text()))
    if not o.wasmtime or (path.stem == "cont" and platform.machine() != "x86_64"):  # its only host with stack switching
        return None
    p, seconds = timed([o.wasmtime, "run", "-C", "cache=n", "-W", "exceptions=y,gc=y,function-references=y,tail-call=y,threads=y",
                                      "-W", "multi-memory=y,memory64=y,max-wasm-stack=67108864,async-stack-size=134217728",
                                      *(["-W", "stack-switching=y"] if path.stem == "cont" else []), "--invoke", "run", str(path), str(arg)])
    if cached:
        cached.parent.mkdir(parents=True, exist_ok=True)
        cached.write_text(json.dumps([outcome(p), seconds]))
    return outcome(p), seconds


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("files", nargs="*")
    ap.add_argument("--scale", type=float, default=1.0)
    ap.add_argument("--seed", default="giant")
    ap.add_argument("--kinds", default=",".join(giant_gen.KINDS))
    ap.add_argument("--args", default="0,1,77")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--cw", default=str(ROOT / "out/clever-wasm"))
    ap.add_argument("--wasmtime", default=os.environ.get("WASMTIME") or shutil.which("wasmtime"))
    ap.add_argument("--wasm-tools", default=os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools"))
    ap.add_argument("--no-interp", action="store_true")
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--oracle-cache", help="directory for Wasmtime's answers")
    ap.add_argument("--keep")
    ap.add_argument("--json")
    o = ap.parse_args()
    rows = []
    with tempfile.TemporaryDirectory(prefix="giant-") as tmp, concurrent.futures.ThreadPoolExecutor(o.jobs) as pool:
        d = pathlib.Path(o.keep or tmp)
        d.mkdir(parents=True, exist_ok=True)

        def make(kind):
            src, dst = d / f"{kind}.wat", d / f"{kind}.wasm"
            src.write_text(giant_gen.KINDS[kind](giant_gen.random.Random(f"{o.seed}/{kind}"), o.scale))
            subprocess.run([o.wasm_tools, "parse", str(src), "-o", str(dst)], check=True)
            return dst
        files = [pathlib.Path(f) for f in o.files] or list(pool.map(make, o.kinds.split(",")))
        jobs = [pool.submit(run, o, f, a) for f in files for a in o.args.split(",")]
        for j in jobs:
            r = j.result()
            rows.append(r)
            t = " ".join(f"{k[:-2]} {r[k]:.2f}s" for k in ("jit_s", "interp_s", "wasmtime_s") if k in r)
            print(f"{'ok  ' if r['ok'] else 'FAIL'} {r['module']:10} {r['arg']:>5}  {r['jit'][:40]:40} interpreted={r['interpreted']} {t}", flush=True)
            if not r["ok"]:
                print("     ", {k: r.get(k) for k in ("jit", "interp", "wasmtime", "why")})
    if o.json:
        pathlib.Path(o.json).write_text(json.dumps(rows, indent=1) + "\n")
    bad = sum(not r["ok"] for r in rows)
    print(f"run_giant: {len(rows)} runs of {len(files)} modules, {bad} failures")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
