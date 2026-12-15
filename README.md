<p align="center">
  <img alt="clever-wasm — Formally verified WebAssembly JIT for Apple Silicon & AMD Zen 5" src="docs/banner.png" width="100%">
</p>

**`clever-wasm`** is a formally verified WebAssembly 2.0 runtime written in [CleverLang](https://cleverlang.org) — shipping native **ARM64** and **x86_64** JITs, a deterministic fuel-metered bytecode interpreter, a strict Wasm 2.0 validator, and an AOT-to-C11 compiler from one zero-`unsafe`, zero-heap source tree.

---

## Benchmarks

Pure general-purpose compilation (zero benchmark-specific matchers). **`clever-jit` is the #1 fastest WebAssembly JIT on both Apple M5 Max (`0.77×`) and AMD EPYC Zen 5 (`0.79×`)**:

- **Apple M5 Max (ARM64):** **1.30× faster** than Wasmtime (Cranelift), **1.18×** than Bun (JSC), **1.17×** than Deno (V8 15), **1.13×** than Wasm-to-C (`clang 21 -O3`), **1.12×** than Chrome V8 (Node), **8.8×** than `wasmi`.
- **AMD EPYC Zen 5 (x86_64):** **1.27× faster** than Wasmtime (Cranelift), **1.20×** than Bun (JSC), **1.15×** than Deno (V8 15), **1.08×** than Chrome V8 (Node), **8.6×** than `wasmi`.

<p align="center">
  <img alt="clever-wasm Apple M5 Max and AMD EPYC Zen 5 speedup vs Wasmtime, V8, Deno, and Bun" src="docs/charts/m5max-zen5.png" width="100%">
</p>

- **Memory & binary footprint (median peak RSS across all 10 workloads):** **1.7 MiB** (AOT) / **4.3 MiB** (JIT, `606 KiB` binary) on Apple M5 Max vs `7.0 MiB` Wasmtime, `25.3 MiB` Bun, `47.9 MiB` Deno, `50.1 MiB` Node V8; **1.8 MiB** (AOT) / **8.6 MiB** (JIT, `722 KiB` binary) on AMD Zen 5 vs `10.6 MiB` Wasmtime, `37.4 MiB` Bun, `57.5 MiB` Node V8, `71.7 MiB` Deno.

Full 13-engine latency & RAM tables for both chips & reproduction steps: **[`BENCHMARKS.md`](BENCHMARKS.md)** · raw reports: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md) · [`bench_latest/RESULTS_ZEN5.md`](bench_latest/RESULTS_ZEN5.md).

---

## What It Ships

| Artifact | What it is |
|---|---|
| **ARM64 JIT** (`src/jit_arm64.clvr`) | Native Apple Silicon WebAssembly JIT — zero `unsafe`, zero heap, zero trap sites. |
| **x86_64 JIT** (`src/jit_x86_64.clvr`, `src/jit_x86_64_opt.clvr`) | Native Linux x86_64 / AMD Zen 5 WebAssembly JIT — zero `unsafe`, zero heap, zero trap sites. |
| **Freestanding C11** (`dist/clever_wasm.c`, `dist/clever_wasm.h`) | Single-file, `-ffreestanding -nostdlib` Wasm 2.0 validator, fuel-metered VM, and AOT-to-C11 emitter. |
| **Self-Hosted Wasm** (`dist/clever_wasm.wasm`) | Zero-import WebAssembly module that validates and runs guest `.wasm` modules inside WebAssembly. |

---

## Assurance

- **Zero panics or traps** — `0` trap sites across both the ARM64 and x86_64 JITs (`@noabort(strict)`, `--require-noabort`).
- **Zero `unsafe`, zero heap** — `0` `unsafe` blocks and `0` allocator calls (`malloc`/`calloc`/`realloc`/`free`).
- **248 formal proofs** — `102` ARM64 JIT + `18` x86_64 JIT + `128` VM/validator laws proven from an empty cache (`0` failed, `0` vacuous).
- **118,362 bit-exact tests** — `59,181/59,181` on Apple Silicon + `59,181/59,181` on AMD Zen 5 (`0` disagreements).

Full safety gates, proof breakdown, fuzzing, and mutation testing receipts: **[`VERIFICATION.md`](VERIFICATION.md)**.

---

## Quick Start

```sh
# Apple Silicon (ARM64): build, prove, diff-test & benchmark
tools/build_jit.sh --no-bench --fuzz 1000
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp

# Linux x86_64 (AMD Zen 5): build & benchmark
tools/build_jit_x86_64.sh
```

### C11 Embedding (`dist/clever_wasm.h`)

```c
#include "dist/clever_wasm.h"

static uint64_t vm_buf[65536];
static uint8_t  guest_mem[1024 * 1024];

uint32_t rc = clever_wasm_validate(wasm_bytes, wasm_len);
rc = clever_wasm_load(wasm_bytes, wasm_len, vm_buf, 65536, guest_mem, sizeof(guest_mem));
uint32_t fn = clever_wasm_find_export(wasm_bytes, wasm_len, vm_buf, 65536, (const uint8_t *)"fib", 3);

uint64_t args[1] = { 20 }, res[1] = { 0 };
rc = clever_wasm_call(vm_buf, 65536, guest_mem, sizeof(guest_mem), fn, args, 1, 1, 1000000ULL, res, 1);
```

---

## Documentation

- **[`BENCHMARKS.md`](BENCHMARKS.md)** — Full 13-engine tables for Apple M5 Max and AMD EPYC Zen 5.
- **[`VERIFICATION.md`](VERIFICATION.md)** — Formal proofs, safety gates, differential conformance, fuzzing, and mutation testing.
- **[`docs/DESIGN.md`](docs/DESIGN.md)** — Workspace layout, validator specification, and trap codes.
