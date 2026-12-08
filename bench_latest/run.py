#!/usr/bin/env python3
"""Build the ten modules and time a warm call per engine in rotating order."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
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
CC = ["cc", "-std=c11", "-O3"]
ENGINES = ["clever-interp", "wasmi", "clever-aot", "wasmtime"]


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

    # Each checksum includes every generated block word / matrix cell.
    yield "chacha20", "chacha20", 32, source("chacha20"), 3635683394
    yield "matmul_i32", "matmul_i32", 24, source("matmul_i32"), 1195664000

    records = [{"id": i, "city": "Zürich", "text": 'a,:[b] "q" \\end', "xy": [i, -i]}
               for i in range(64)]
    document = "".join(json.dumps(r, ensure_ascii=False) + "\n" for r in records).encode()
    # Skip complete JSON string tokens before enumerating structural byte positions.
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
        subprocess.run([*CC, shim, HERE / "aot_main.c", "-o", tmp / name], check=True)
        rows.append(dict(name=name, export=export, arg=arg, result=expected,
                         wasm_sha256=hashlib.sha256(module.read_bytes()).hexdigest(), samples={}))
    return rows


def measure(engine, tmp, row, jit):
    name, export, arg = row["name"], row["export"], row["arg"]
    module = tmp / f"{name}.wasm"
    timing = "ns"
    if engine == "clever-aot":
        cmd = [tmp / name, arg]
    elif engine == "clever-jit":
        cmd = [jit, "exec", module, export, 1, arg]
        timing = "jit_ns"
    else:
        cmd = [TARGET / "release/latest-bench", engine, module, export, arg]
    line = output(*cmd)
    kv = fields(line)
    ns, value = int(kv[timing]), int(kv["res"])
    if ns <= 0 or value != row["result"] or int(kv.get("warm", value)) != row["result"]:
        raise RuntimeError(f"{engine} / {name}: expected {row['result']}, worker returned {line!r}")
    return ns


def markdown(data):
    meta, engines = data["host"], data["engines"]
    lines = ["# WebAssembly execution on " + meta["cpu"], "",
             f"Measured {data['utc']} on {meta['os']} ({meta['arch']}, {meta['cores']} logical CPUs).",
             f"Wasmtime {data['versions']['wasmtime']} uses Cranelift. wasmi {data['versions']['wasmi']} uses its default interpreter dispatch.",
             "", "Median warm export latency in microseconds. The result column shows the unsigned i32 bits.",
             "", "| Workload | Argument | Result | " + " | ".join(engines) + " |",
             "|---|---:|---:|" + "---:|" * len(engines)]
    for row in data["workloads"]:
        times = [f"{median(row['samples'][e])/1000:,.2f}" for e in engines]
        lines.append(f"| {row['name']} | {row['arg']} | {row['result']} | " + " | ".join(times) + " |")
    count = sum(len(samples) for row in data["workloads"] for samples in row["samples"].values())
    lines += ["", f"All {count} timed results matched their expected 32-bit value.",
              f"Across {data['rounds']} rounds the harness rotated workload and engine order. Each cell used a fresh process and instance, one warmup, then one timed invocation on the same instance.",
              "Timings exclude process startup, Wasm compilation, C compilation, instantiation, and warmup. The clever interpreter meters fuel. The other built-in engines run unmetered.",
              "", "The last three workloads generate 32 ChaCha20 blocks, multiply two 24 × 24 integer matrices, and scan 64 UTF-8 JSON records. Each returns a checksum.",
              "", f"The run used {meta['rustc']}, {meta['cc']}, and WABT {meta['wabt']}. C uses C11 at -O3 and Rust uses the Cargo release profile.",
              f"The one-minute load average was {meta['load_start']:.2f} at the first round and {meta['load_end']:.2f} after the last.",
              "", "Run `python3 bench_latest/run.py` from the repository root. Per-round nanosecond samples, module hashes and engine order are in `out/bench_latest/results.json`.", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument("--clever-jit-bin", type=Path)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    jit = args.clever_jit_bin.resolve() if args.clever_jit_bin else None
    if jit and not (jit.is_file() and os.access(jit, os.X_OK)):
        parser.error("--clever-jit-bin must name an executable file")
    engines = ENGINES + (["clever-jit"] if jit else [])
    OUT.mkdir(parents=True, exist_ok=True)
    lock = tomllib.loads((HERE / "Cargo.lock").read_text())
    data = dict(utc=datetime.now(timezone.utc).isoformat(timespec="seconds"), rounds=args.rounds,
                engines=engines, versions={p["name"]: p["version"] for p in lock["package"]
                                           if p["name"] in ("wasmi", "wasmtime")}, schedule=[])
    if jit:
        data["jit"] = dict(binary=str(jit), sha256=hashlib.sha256(jit.read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory(dir=OUT) as td:
        tmp = Path(td)
        rows = data["workloads"] = build(tmp)
        cpu = output("sysctl", "-n", "machdep.cpu.brand_string") if sys.platform == "darwin" else platform.processor()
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
                    ns = measure(engine, tmp, row, jit)
                    row["samples"].setdefault(engine, []).append(ns)
            data["schedule"].append(schedule)
            print(f"Round {r+1}/{args.rounds} passed", flush=True)
        data["host"]["load_end"] = os.getloadavg()[0]
        report = markdown(data)
        (tmp / "results.json").write_text(json.dumps(data, indent=2) + "\n")
        (tmp / "results.json").replace(OUT / "results.json")
        report_name = "RESULTS_M5MAX.md" if cpu == "Apple M5 Max" else "RESULTS.md"
        (tmp / report_name).write_text(report)
        (tmp / report_name).replace(HERE / report_name)


if __name__ == "__main__":
    main()
