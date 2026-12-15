#!/usr/bin/env python3
"""Build the ten modules and benchmark clever-aot, clever-jit, clever-interp, wasmi, and all Wasmtime/Cranelift modes."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import runpy
from statistics import median
import subprocess
import sys
import tempfile
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
OUT = ROOT / "out/bench_latest"
TARGET = ROOT / "out/target"
CC = ["cc", "-std=c11", "-O3", "-mcpu=native" if platform.machine() in ("arm64", "aarch64") else "-march=native"]
DEFAULT_ENGINES = [
    "clever-aot",
    "clever-jit",
    "wasmtime-speed",
    "wasmtime-speed-size",
    "wasmtime-none",
    "wasmtime-no-guard",
    "wasmtime-fuel",
    "wasmtime-pulley",
    "wasmi",
    "clever-interp",
]


def output(*args):
    return subprocess.check_output(list(map(str, args)), text=True).strip()


def fields(line):
    return dict(word.split("=", 1) for word in line.split() if "=" in word)


def workloads():
    original = runpy.run_path(str(ROOT / "bench/bench_all.py"))["WORKLOADS"]
    reference = json.loads((ROOT / "bench/results/latest.json").read_text())
    expected = {row["name"]: row["result"] for row in reference["execution"]}
    for name, export, (arg,), _, wat in original:
        yield name, export, arg, wat, expected[name]

    def source(name):
        return (HERE / "workloads" / (name + ".wat")).read_text()

    yield "chacha20", "chacha20", 32, source("chacha20"), 3635683394
    yield "matmul_i32", "matmul_i32", 24, source("matmul_i32"), 1195664000

    records = [{"id": i, "city": "Zürich", "text": 'a,:[b] "q" \\end', "xy": [i, -i]}
               for i in range(64)]
    document = "".join(json.dumps(r, ensure_ascii=False) + "\n" for r in records).encode()
    checksum = 0
    for token in re.finditer(rb'"(?:[^"\\]|\\.)*"|[][{}:,]', document):
        if token[0][:1] != b'"':
            checksum = (31 * checksum + token.start()) & 0xffffffff
    wat = source("json_scan").replace("@JSON_BYTES@", "".join(f"\\{b:02x}" for b in document))
    yield "json_scan", "json_scan", len(document), wat, checksum


def build(tmp):
    subprocess.run(["cargo", "build", "--release", "--locked", "--manifest-path",
                    HERE / "Cargo.toml", "--target-dir", TARGET], check=True)
    emitter = tmp / "emit"
    subprocess.run([*CC, ROOT / "tests/conformance/cw_cli.c", ROOT / "dist/clever_wasm.c",
                    "-o", emitter], check=True)
    rows = []
    for name, export, arg, wat, expected in workloads():
        module = tmp / f"{name}.wasm"
        watfile = module.with_suffix(".wat")
        watfile.write_text(wat)
        output("wat2wasm", watfile, "-o", module)
        emitted = tmp / f"{name}.c"
        status = output(emitter, "aot", module, emitted)
        if fields(status).get("status") != "0":
            raise RuntimeError(f"{name} AOT emit failed ({status})")
        shim = tmp / f"{name}_host.c"
        shim.write_text(f'''#include "{name}.c"
static uint8_t memory[4 * 1024 * 1024];
static cw_ctx_t ctx = {{.mem = memory, .mem_len = sizeof(memory), .fuel = 5000000000ULL}};
void init(void) {{ cw_init(&ctx); }}
uint32_t trap(void) {{ return ctx.trap; }}
uint32_t invoke(uint32_t arg) {{ return (uint32_t)cw_exp_{export}(&ctx, arg); }}
''')
        subprocess.run([*CC, "-Wno-unused-function", "-Wno-unused-label", "-Wno-unused-variable",
                        shim, HERE / "aot_main.c", "-o", tmp / name], check=True)
        rows.append(dict(name=name, export=export, arg=arg, result=expected,
                         wasm_sha256=hashlib.sha256(module.read_bytes()).hexdigest(), samples={}))
    return rows


def measure(engine, tmp, row, jit, iters, warmup_ms):
    name, export, arg = row["name"], row["export"], row["arg"]
    module = tmp / f"{name}.wasm"
    timing = "ns"
    if engine == "clever-aot":
        cmd = [tmp / name, arg, iters, warmup_ms]
    elif engine == "clever-jit":
        cmd = [jit, "--no-interp", "--warmup-ms", warmup_ms, module, export, iters, arg]
        timing = "jit_ns"
    elif engine == "v8-node":
        cmd = ["node", "--no-liftoff", HERE / "js_worker.mjs", module, export, arg, iters, warmup_ms]
    elif engine == "v8-deno":
        cmd = ["deno", "run", "--v8-flags=--no-liftoff", "--allow-read", HERE / "js_worker.mjs", module, export, arg, iters, warmup_ms]
    elif engine == "jsc-bun":
        cmd = ["bun", HERE / "js_worker.mjs", module, export, arg, iters, warmup_ms]
    else:
        cmd = [TARGET / "release/latest-bench", engine, module, export, arg, iters, warmup_ms]
    line = output(*cmd)
    kv = fields(line)
    ns, value = int(kv[timing]), int(kv["res"])
    if ns <= 0 or value != row["result"] or int(kv.get("warm", value)) != row["result"]:
        raise RuntimeError(f"{engine} / {name}: expected {row['result']}, worker returned {line!r}")
    if engine == "clever-jit" and int(kv.get("native", "0")) != 1:
        raise RuntimeError(f"clever-jit did not run natively on {name}: {line!r}")
    return ns


def markdown(data):
    meta, engines = data["host"], data["engines"]
    lines = ["# WebAssembly execution on " + meta["cpu"], "",
             f"Measured {data['utc']} on {meta['os']} ({meta['arch']}, {meta['cores']} logical CPUs).",
             f"Wasmtime {data['versions']['wasmtime']} (Cranelift Speed, SpeedAndSize, None, No-Guard, Fuel, Pulley64) & wasmi {data['versions']['wasmi']}.",
             "",
             f"Min across {data['rounds']} rotated launches of per-launch median warm latency in microseconds ({data['iters']} timed calls after {data['warmup_ms']} ms warmup).",
             "", "| Workload | Arg | " + " | ".join(engines) + " |",
             "|---|---:|" + "---:|" * len(engines)]
    for row in data["workloads"]:
        times = [f"{min(row['samples'][e])/1000:,.2f}" for e in engines]
        lines.append(f"| {row['name']} | {row['arg']} | " + " | ".join(times) + " |")
    if "wasmtime-speed" in engines:
        gm = []
        for e in engines:
            ratios = [min(r["samples"][e]) / min(r["samples"]["wasmtime-speed"]) for r in data["workloads"]]
            g = math.exp(sum(math.log(x) for x in ratios) / len(ratios))
            gm.append(f"**{g:.2f}×**")
        lines.append("| **Geomean vs `wasmtime-speed`** | | " + " | ".join(gm) + " |")
    count = sum(len(samples) for row in data["workloads"] for samples in row["samples"].values())
    lines += ["", f"All {count} timed launch cells matched their exact expected 32-bit result.",
              f"Toolchain: {meta['rustc']}, {meta['cc']}, WABT {meta['wabt']}. Load1: {meta['load_start']:.2f} → {meta['load_end']:.2f}.", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--iters", type=int, default=25)
    parser.add_argument("--warmup-ms", type=int, default=50)
    parser.add_argument("--clever-jit-bin", type=Path, default=ROOT / "out/jit_bench")
    parser.add_argument("--engines", default="")
    parser.add_argument("--no-write", action="store_true")
    args = parser.parse_args()
    jit = args.clever_jit_bin.resolve() if args.clever_jit_bin else None
    engines = [e for e in args.engines.split(",") if e] if args.engines else list(DEFAULT_ENGINES)
    if "clever-jit" in engines and (not jit or not (jit.is_file() and os.access(jit, os.X_OK))):
        engines.remove("clever-jit")
        jit = None
    OUT.mkdir(parents=True, exist_ok=True)
    lock = tomllib.loads((HERE / "Cargo.lock").read_text())
    data = dict(utc=datetime.now(timezone.utc).isoformat(timespec="seconds"), rounds=args.rounds,
                iters=args.iters, warmup_ms=args.warmup_ms, engines=engines,
                versions={p["name"]: p["version"] for p in lock["package"]
                          if p["name"] in ("wasmi", "wasmtime")}, schedule=[])
    if "clever-jit" in engines and jit:
        data["jit"] = dict(binary=str(jit), sha256=hashlib.sha256(jit.read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory(dir=OUT) as td:
        tmp = Path(td)
        rows = data["workloads"] = build(tmp)
        if sys.platform == "darwin":
            cpu = output("sysctl", "-n", "machdep.cpu.brand_string")
        else:
            cpu = platform.processor()
            try:
                for ln in Path("/proc/cpuinfo").read_text().splitlines():
                    if ln.startswith("model name") and ":" in ln:
                        cpu = ln.split(":", 1)[1].strip()
                        break
            except OSError:
                pass
        data["clever_c_sha256"] = hashlib.sha256((ROOT / "dist/clever_wasm.c").read_bytes()).hexdigest()
        data["host"] = dict(cpu=cpu, os=platform.platform(), arch=platform.machine(), cores=os.cpu_count(),
                            rustc=output("rustc", "--version"), cc=output("cc", "--version").splitlines()[0],
                            wabt=output("wat2wasm", "--version"), load_start=os.getloadavg()[0])
        for r in range(args.rounds):
            schedule = []
            for i in range(len(rows)):
                workload_index = (i + r) % len(rows)
                row = rows[workload_index]
                offset = (workload_index + r) % len(engines)
                order = engines[offset:] + engines[:offset]
                schedule.append(dict(workload=row["name"], engines=order))
                for engine in order:
                    ns = measure(engine, tmp, row, jit, args.iters, args.warmup_ms)
                    row["samples"].setdefault(engine, []).append(ns)
            data["schedule"].append(schedule)
            print(f"Round {r+1}/{args.rounds} passed", flush=True)
        data["host"]["load_end"] = os.getloadavg()[0]
        report = markdown(data)
        if not args.no_write:
            (tmp / "results.json").write_text(json.dumps(data, indent=2) + "\n")
            (tmp / "results.json").replace(OUT / "results.json")
            if cpu == "Apple M5 Max":
                report_name = "RESULTS_M5MAX.md"
            elif "EPYC 9B45" in cpu:
                report_name = "RESULTS_ZEN5.md"
            else:
                report_name = "RESULTS.md"
            (tmp / report_name).write_text(report)
            (tmp / report_name).replace(HERE / report_name)
        print("\n" + report)


if __name__ == "__main__":
    main()
