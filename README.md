<p align="center">
  <img alt="clever-wasm — The fastest WebAssembly engine on Apple Silicon. Formally verified." src="docs/banner.png" width="100%">
</p>

**`clever-wasm`** is a formally verified WebAssembly 2.0 runtime written in [CleverLang](https://cleverlang.org) — shipping an Apple Silicon ARM64 JIT, a deterministic fuel-metered bytecode interpreter, a strict Wasm 2.0 validator, and an AOT-to-C11 compiler from one zero-`unsafe`, zero-heap source tree.

---

## Benchmarks

Wins **all 10 benchmarks** in the suite on Apple M5 Max — **2.42× faster** than Chrome's V8 (Node), **2.64× faster** than Deno (V8 15.0), **2.73× faster** than Bun (JavaScriptCore), **3.03× faster** than Wasmtime (Cranelift), and **20.4× faster** than `wasmi`.

<p align="center">
  <img alt="clever-wasm Apple M5 Max 10-benchmark speedup vs Wasmtime, Chrome V8, and Bun" src="docs/charts/m5max.png" width="100%">
</p>

Full 13-engine tables, methodology, and reproduction commands: **[`BENCHMARKS.md`](BENCHMARKS.md)** · raw report: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md).

---

## What It Ships

| Artifact | What it is |
|---|---|
| **ARM64 JIT** (`src/jit_arm64.clvr`) | Native Apple Silicon WebAssembly JIT with zero `unsafe`, zero heap, and exact Wasm trap & stack-limit semantics. |
| **Freestanding C11** (`dist/clever_wasm.c`, `dist/clever_wasm.h`) | Single-file, `-ffreestanding -nostdlib` Wasm 2.0 validator, fuel-metered VM, and AOT-to-C11 emitter. |
| **Self-Hosted Wasm** (`dist/clever_wasm.wasm`) | Zero-import WebAssembly module that validates and runs guest `.wasm` modules inside WebAssembly. |

---

## Assurance

- **Zero panics or traps** — `0` trap sites across all 127 JIT functions (`@noabort(strict)`, `--require-noabort`).
- **Zero `unsafe`, zero heap** — `0` `unsafe` blocks and `0` allocator calls (`malloc`/`calloc`/`realloc`/`free`).
- **230 formal proofs** — `102/102` JIT laws + `128/128` VM/validator laws proven from an empty cache (`0` failed, `0` vacuous).
- **59,181 bit-exact tests** — `0` disagreements across conformance, adversarial, matrix, and fuzz differential suites.

Full safety gates, proof breakdown, fuzzing, and mutation testing receipts: **[`VERIFICATION.md`](VERIFICATION.md)**.

---

## Quick Start

```sh
# Build the verified ARM64 JIT, verify all 230 proofs, and run 59,181 diff tests
tools/build_jit.sh --no-bench --fuzz 1000

# Reproduce the 13-engine benchmark suite
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp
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

- **[`BENCHMARKS.md`](BENCHMARKS.md)** — Full 13-engine Apple M5 Max results and reproduction steps.
- **[`VERIFICATION.md`](VERIFICATION.md)** — Formal proofs, safety gates, differential conformance, fuzzing, and mutation testing.
- **[`docs/DESIGN.md`](docs/DESIGN.md)** — Workspace layout, validator specification, and trap codes.
