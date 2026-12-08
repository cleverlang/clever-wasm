#!/usr/bin/env python3
"""ARM64 JIT benchmarks: clever-wasm JIT vs clever-wasm AOT-C vs wasmtime (Cranelift) on this host.

Runs the 7 execution workloads of bench/bench_all.py (identical WAT, identical arguments:
fib(28), sieve(50000), sha256(64 blocks), crc32(16 KiB), quicksort(4096), memscan(32 KiB),
bsearch(16384 x 4000)) on the same .wasm bytes in:

  - clever-wasm ARM64 JIT        (out/jit_bench: verified compiler, native code, W^X image)
  - clever-wasm AOT-C            (cw_cli aot from dist/, then clang -O3 -march=native, as bench_all.py)
  - wasmtime 28 (Cranelift JIT)  (bench/rust_runner bench-exec, --release)
  - wasmi 0.40 (interpreter)     (bench/rust_runner bench-exec, for reference)
  - clever-wasm interpreter      (verified, fuel-metered; for reference, 5 calls, first launch only)

and asserts that every engine returns the same result on every launch.

Method. One instance per engine, state kept across calls (as bench_all.py). Each engine process
is launched --launches times per workload, interleaved (jit, aot, wasmtime, jit, aot, ...). Within
a launch: warm-up (the C harnesses call until --warmup-ms has elapsed; the Rust runner makes one
warm-up call after its wasmi pass), then --iters timed calls; the launch reports the median
latency of one call. The headline statistic for every engine is the MINIMUM over launches of the
per-launch median (interference only adds time); the median and maximum over launches are kept in
the JSON as the spread. Clocks: CLOCK_MONOTONIC_RAW (ns) in both C harnesses, Instant in Rust.

    bench/bench_jit.py [--iters N] [--launches L] [--warmup-ms W] [--only fib,sieve,...] [--json PATH]
"""
import argparse
import json
import os
import platform
import subprocess
import sys
import tempfile
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(REPO, "bench"))
import bench_all  # noqa: E402  (WORKLOADS, wat2wasm, parse_kv, RUST_BIN)

OUT = os.path.join(REPO, "out", "bench")
JIT_BENCH = os.path.join(REPO, "out", "jit_bench")
CW_CLI = os.path.join(OUT, "cw_cli")
RUST_BIN = bench_all.RUST_BIN
AOT_CFLAGS = ["-std=c11", "-O3", "-march=native", "-Wno-unused-function", "-Wno-unused-label",
              "-Wno-unused-variable", "-Wno-unused-but-set-variable"]


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)} failed ({r.returncode}): {r.stdout} {r.stderr}")
    return bench_all.parse_kv(r.stdout)


def build_tools():
    os.makedirs(OUT, exist_ok=True)
    if not os.path.exists(JIT_BENCH):
        raise SystemExit("out/jit_bench missing: run tools/build_jit_bin.sh first")
    if not os.path.exists(RUST_BIN):
        subprocess.run(["cargo", "build", "--release"], cwd=os.path.join(REPO, "bench", "rust_runner"), check=True)
    src = [os.path.join(REPO, "tests", "conformance", "cw_cli.c"), os.path.join(REPO, "dist", "clever_wasm.c")]
    if not os.path.exists(CW_CLI) or any(os.path.getmtime(s) > os.path.getmtime(CW_CLI) for s in src):
        subprocess.run(["clang"] + AOT_CFLAGS + src + ["-o", CW_CLI], check=True)


def build_aot(wasm_path, name, export_name, call_args, iters, warmup_ms, td):
    """bench_all.bench_aot's driver, with the JIT harness's clock and warm-up (see module doc)."""
    aot_c = os.path.join(td, f"aot_{name}.c")
    r_emit = subprocess.run([CW_CLI, "aot", wasm_path, aot_c], capture_output=True, text=True, check=True)
    if int(bench_all.parse_kv(r_emit.stdout)["status"]) != 0:
        raise RuntimeError(f"AOT emit failed on {name}: {r_emit.stdout}")
    drv = os.path.join(td, f"aot_drv_{name}.c")
    exe = os.path.join(td, f"aot_exe_{name}")
    arg_str = ", ".join([f"{a}ULL" for a in call_args])
    call_expr = f"cw_exp_{export_name}(&ctx" + (f", {arg_str}" if arg_str else "") + ")"
    with open(drv, "w") as f:
        f.write(f"""#define _DARWIN_C_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "{aot_c}"
static uint64_t now_ns(void){{struct timespec ts;clock_gettime(CLOCK_MONOTONIC_RAW,&ts);return (uint64_t)ts.tv_sec*1000000000ULL+(uint64_t)ts.tv_nsec;}}
static int cmp_u64(const void*a,const void*b){{uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;return (x>y)-(x<y);}}
int main(void){{
  static uint8_t mem[4*1024*1024];
  cw_ctx_t ctx={{mem,sizeof(mem),2,65536,0,5000000000ULL,{{0}}}};
  cw_init(&ctx);
  uint64_t r=0;
  uint64_t w0=now_ns();
  for(unsigned w=0;w<3||now_ns()-w0<{int(warmup_ms)}ULL*1000000ULL;w++){{ctx.fuel=5000000000ULL;r={call_expr};}}
  if(ctx.trap){{fprintf(stderr,"aot trap=%u\\n",ctx.trap);return 1;}}
  uint64_t iters={iters}ULL;
  uint64_t *s=malloc(iters*sizeof(uint64_t));
  volatile uint64_t sink=0;
  for(uint64_t i=0;i<iters;i++){{
    ctx.fuel=5000000000ULL;
    uint64_t t0=now_ns();
    r={call_expr};
    uint64_t t1=now_ns();
    sink^=r;
    s[i]=t1-t0;
  }}
  if(ctx.trap){{fprintf(stderr,"aot trap=%u\\n",ctx.trap);return 1;}}
  qsort(s,iters,sizeof(uint64_t),cmp_u64);
  printf("aot_ns=%llu res=%llu\\n",(unsigned long long)s[iters/2],(unsigned long long)r);
  free(s);
  return 0;
}}
""")
    subprocess.run(["clang"] + AOT_CFLAGS + [drv, "-o", exe], check=True)
    return exe


def spread(xs):
    xs = sorted(xs)
    return {"min": xs[0], "median": xs[len(xs) // 2], "max": xs[-1], "launches": xs}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iters", type=int, default=41, help="timed calls per launch (median reported)")
    ap.add_argument("--launches", type=int, default=5, help="process launches per engine and workload")
    ap.add_argument("--warmup-ms", type=int, default=150, help="time-based warm-up in the C harnesses")
    ap.add_argument("--only", default="", help="comma-separated workload names")
    ap.add_argument("--json", default=os.path.join(OUT, "jit_bench.json"))
    ap.add_argument("--no-interp", action="store_true", help="skip the (slow) verified interpreter column")
    args = ap.parse_args()
    build_tools()
    only = set(x for x in args.only.split(",") if x)
    cc = subprocess.run(["clang", "--version"], capture_output=True, text=True).stdout.splitlines()[0]
    meta = {
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "machine": platform.machine(),
        "os": platform.platform(),
        "cpu": subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip(),
        "cc": cc,
        "iters": args.iters,
        "launches": args.launches,
        "warmup_ms": args.warmup_ms,
        "statistic": "min over launches of the per-launch median latency of one call",
        "load1_start": round(os.getloadavg()[0], 2),
        "workloads": [],
    }
    rows = []
    with tempfile.TemporaryDirectory(prefix="cw-jit-bench-") as td:
        for name, exp, cargs, _iters, wat in bench_all.WORKLOADS:
            if only and name not in only:
                continue
            wp = os.path.join(td, f"{name}.wasm")
            bench_all.wat2wasm(wat, wp)
            sargs = [str(a) for a in cargs]
            aot_exe = build_aot(wp, name, exp, cargs, args.iters, args.warmup_ms, td)
            t = {"jit": [], "aot": [], "wasmtime": [], "wasmi": []}
            jit0 = None
            for launch in range(args.launches):
                interp = launch == 0 and not args.no_interp
                jit = run([JIT_BENCH] + ([] if interp else ["--no-interp"]) + ["--warmup-ms", str(args.warmup_ms),
                          wp, exp, str(args.iters)] + sargs)
                aot = run([aot_exe])
                rs = run([RUST_BIN, "bench-exec", wp, exp, str(args.iters)] + sargs)
                res = {"jit": int(jit["res"]), "aot": int(aot["res"]), "wasmtime": int(rs["res"])}
                if interp:
                    res["interp"] = int(jit["interp_res"])
                if len(set(res.values())) != 1 or int(jit["status"]) != 0 or int(jit["native"]) != 1:
                    raise SystemExit(f"RESULT MISMATCH on {name} (launch {launch}): {res} jit_status={jit['status']} native={jit['native']}")
                if jit0 is None:
                    jit0 = jit
                t["jit"].append(int(jit["jit_ns"]))
                t["aot"].append(int(aot["aot_ns"]))
                t["wasmtime"].append(int(rs["wasmtime_ns"]))
                t["wasmi"].append(int(rs["wasmi_ns"]))
            row = {
                "name": name,
                "export": exp,
                "args": cargs,
                "result": int(jit0["res"]),
                "native": int(jit0["native"]),
                "jit_ns": min(t["jit"]),
                "aot_ns": min(t["aot"]),
                "wasmtime_ns": min(t["wasmtime"]),
                "wasmi_ns": min(t["wasmi"]),
                "interp_ns": int(jit0["interp_ns"]),
                "jit_compile_ns": int(jit0["compile_ns"]),
                "jit_code_bytes": 4 * int(jit0["code_words"]),
                "spread": {k: spread(v) for k, v in t.items()},
            }
            rows.append(row)
            print(f"  {name:10} res={row['result']:10d} | jit={row['jit_ns']/1e3:9.1f} us"
                  f" | aot-c={row['aot_ns']/1e3:9.1f} us | wasmtime={row['wasmtime_ns']/1e3:9.1f} us"
                  f" | jit/wasmtime={row['jit_ns']/max(1,row['wasmtime_ns']):.2f}x jit/aot-c={row['jit_ns']/max(1,row['aot_ns']):.2f}x"
                  f" | launch spread max/min jit {max(t['jit'])/min(t['jit']):.2f} aot {max(t['aot'])/min(t['aot']):.2f}"
                  f" wt {max(t['wasmtime'])/min(t['wasmtime']):.2f}", flush=True)
    meta["workloads"] = rows
    meta["load1_end"] = round(os.getloadavg()[0], 2)
    os.makedirs(os.path.dirname(args.json), exist_ok=True)
    with open(args.json, "w") as f:
        json.dump(meta, f, indent=2)
    print()
    print(markdown(meta))
    print(f"\nwrote {os.path.relpath(args.json, REPO)}")


def geomean(xs):
    import math
    return math.exp(sum(math.log(x) for x in xs) / len(xs)) if xs else 0.0


def markdown(meta):
    lines = [
        "| Workload | Result | clever-wasm JIT | wasmtime 28 (Cranelift) | JIT / wasmtime | clever-wasm AOT-C (clang -O3) | JIT / AOT-C | wasmi | verified interp | JIT compile | JIT code |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]

    def us(ns):
        return f"{ns/1e3:,.1f} µs"
    rw, ra = [], []
    for r in meta["workloads"]:
        args = "(" + ", ".join(str(a) for a in r["args"]) + ")"
        rw.append(r["jit_ns"] / max(1, r["wasmtime_ns"]))
        ra.append(r["jit_ns"] / max(1, r["aot_ns"]))
        lines.append(
            f"| `{r['name']}{args}` | `{r['result']}` | **{us(r['jit_ns'])}** | {us(r['wasmtime_ns'])} | **{rw[-1]:.2f}x** | {us(r['aot_ns'])}"
            f" | {ra[-1]:.2f}x | {us(r['wasmi_ns'])} | {us(r['interp_ns']) if r['interp_ns'] else '-'}"
            f" | {us(r['jit_compile_ns'])} | {r['jit_code_bytes']:,} B |")
    lines.append(f"| **geometric mean** | | | | **{geomean(rw):.2f}x** | | {geomean(ra):.2f}x | | | | |")
    return "\n".join(lines)


if __name__ == "__main__":
    main()
