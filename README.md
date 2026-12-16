<p align="center">
  <img alt="clever-wasm — Formally verified WebAssembly JIT for Apple Silicon & AMD Zen 5" src="docs/banner.png" width="100%">
</p>

**`clever-wasm`** is a formally verified WebAssembly 2.0/3.0 runtime written in [CleverLang](https://cleverlang.org) — shipping native **ARM64** and **x86_64 (AVX2)** JITs, a deterministic fuel-metered bytecode interpreter, a strict Wasm validator, an AOT-to-C11 compiler, and a native Linux 7.3.8 (`unkernel.wasm`) fiber host from one zero-`unsafe`, zero-heap source tree.

---

## Benchmarks

Pure general-purpose compilation (zero benchmark-specific matchers, strict IEEE-754, zero FMA contraction).

### Official `wasm.fyi` 152-Workload Suite (Apple M5 Max & AMD EPYC Zen 5)

| Chip | `cleverWASM` Pass | Steady GM | vs Rivals (Steady) | Peak RSS Med | End-to-End GM |
|---|---:|---:|---|---:|---:|
| **Apple M5 Max (ARM64)** | **152/152** | **`192.8–202.8 µs`** | **Beats V8 TurboFan** (`203.2 µs`), **JSC OMG** (`207.2 µs`), **Wago** (`268.7 µs`, 25%+ faster); wins **PolyBench** (`19.1 vs 20.2 µs`) & **Calls** (`241 vs 469 µs`) | **`3.70 MiB`** (**14.8× < V8**) | **`3.58 ms`** (**152/152 #1**, **14.5× < V8**) |
| **AMD EPYC Zen 5 (x86_64)** | **152/152** *(+152/152 `ocorp`)* | **`270.4 µs`** (**#1**) | **#1 Steady, #1 First-Call, #1 E2E, #1 RSS — beats V8 TurboFan** (`270.7 µs`), **Wasmtime** (`312.2 µs`), **Wago** (`346.8 µs`), **V8 Default** (`383.6 µs`), **wazero** (`577.9 µs`); **PolyBench `0.85×` V8** (23/30 wins via native 512-bit AVX-512) | **`5.47 MiB`** (**11.9× < V8**) | **`3.12 ms`** (**#1**, **19.1× < V8**) |

### Real Linux 7.3.8 (`unkernel.wasm`) on `cleverWASM`
- Compiles **15,849 / 15,849** Linux 7.3.8 + `kwemu` functions (**100.00% native ARM64**, `0` traps, `0` panics) + native ARM64 **`kwemu` host-JIT bridge** (`jit/unkernel_kwemu_jit.c`, `5×` faster block compile than V8).
- **Beats Node/V8 TurboFan+JSPI on EVERY single Linux 7.3.8 workload** at **2.08× lower Peak RSS (`121.1 vs 251.4 MiB`)**: boot in **`29.3 ms`** (**4.90× faster**), `sha256sum` **1.59× faster** (`53.8 vs 85.5 ms`), `sort` **1.44× faster** (`131.8 vs 189.3 ms`), `gzip` **1.38× faster** (`112.3 vs 154.9 ms`), `ash` **1.27× faster** (`193.1 vs 245.6 ms`), combined suite **`397.5 vs 493.5 ms` (1.24× faster)**.

### Libsodium 96-Test Cryptographic Suite (Zen 5, `lime1`)
- **`106/106` modules (`12,607/12,607` functions) 100% native**, **beating `Wasmtime 48.0.11` (`1.790×` vs `1.943×` native = 1.085× faster)** — including `secretbox_easy2` (**1.68×**), `box_easy2` (**1.56×**), `kem` (**0.84×**), `kem_mlkem768` (**0.89×**), `pqsign_mldsa44` (**0.91×**), and `pwhash_scrypt` (**0.93× native**).

### Core 10-Workload Suite
- **`clever-jit` is #1 on both Apple M5 Max (`0.77×` Wasmtime) and AMD EPYC Zen 5 (`0.79×` Wasmtime)** — faster than Wasmtime, Bun (JSC), Deno (V8), and Chrome V8 (Node).

<p align="center">
  <img alt="clever-wasm Apple M5 Max and AMD EPYC Zen 5 speedup vs Wasmtime, V8, Deno, and Bun" src="docs/charts/m5max-zen5.png" width="100%">
</p>

Full **`wasm.fyi` 152-workload**, **Linux 7.3.8 `unkernel`**, **13-engine**, and **RAM** tables & reproduction steps: **[`BENCHMARKS.md`](BENCHMARKS.md)** · raw reports: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md) · [`bench_latest/RESULTS_ZEN5.md`](bench_latest/RESULTS_ZEN5.md).

---

## What It Ships

| Artifact | What it is |
|---|---|
| **ARM64 JIT** (`src/arm64_{enc,state,alu,mem,fp,simd,inline_call,fn}.clvr`) | Native Apple Silicon WebAssembly JIT with NEON loop vectorization — zero `unsafe`, zero heap, zero trap sites. |
| **x86_64 JIT** (`src/x86_64_{enc,fp,avx2,emit}.clvr`, `src/jit_x86_64_opt.clvr`) | Native Linux x86_64 / AMD Zen 5 JIT with VEX AVX + strict IEEE-754 256-bit AVX2 — zero `unsafe`, zero heap, zero trap sites. |
| **SIMD128 JIT** (`src/jit_simd128_{core,arm64,x86_64}.clvr`) | Native NEON and AVX2 / AVX-512 code for every `0xFD` `simd128` and `relaxed-simd` instruction, bit-exact with the interpreter (canonical NaNs, no fused multiply-add) — zero `unsafe`, zero heap, zero trap sites, `52` BV laws (`src/jit_simd128_laws.clvr`). |
| **Wide-arithmetic JIT** (`src/jit_wide_arith.clvr`) | Native `ADDS`/`ADC`, `SUBS`/`SBC`, `MUL` + `UMULH`/`SMULH` (ARM64) and `ADD`/`ADC`, `SUB`/`SBB`, `MULX`, `IMUL` (x86_64) for the four Wasm 3.0 wide-arithmetic instructions, with results written straight into the destination locals' registers — zero `unsafe`, zero heap, zero trap sites, `16` BV laws on the register schedules and encodings (`src/jit_wide_laws.clvr`, [design and measurements](docs/WIDE_ARITH_JIT.md)). |
| **VM & Validator** (`src/vm_{layout,compile,exec}.clvr`, `src/validator.clvr`, `src/float_ops.clvr`) | Strict Wasm 2.0 + tail-call/extended-const + Wasm 3.0 `multi-memory`/`memory64` validator & deterministic fuel-metered IEEE-754 VM (official Wasm 3.0 spec suite: `63,583` pass / `0` fail / `1,844` not executable by the harness, via `tests/conformance/run_wasm3_spec.py`). |
| **Component Model** (`src/component_model.clvr`, `src/component_laws.clvr`) | Component binary decoder + validator and Canonical ABI lift/lower engine (UTF-8 / UTF-16 / Latin-1 strings, lists, records, variants, flags, options, results, own/borrow handle tables) — zero `unsafe`, zero heap, zero trap sites, `39` BV laws. |
| **WASI CLI Runner** (`jit/clever_wasm_cli.c`, `jit/wasi_p1.c`, `jit/component_host.c`, `jit/wasi_p2.c`) | `clever-wasm run foo.wasm` runs core modules (WASI Preview 1) and components (WASI Preview 2: `wasi:cli`, `io`, `clocks`, `random`, `filesystem`) on either JIT, with sandboxed preopens. Host C, not formally verified. |
| **Linux 7.3.8 Fiber Host** (`jit/unkernel_host.c`, `jit/fiber_arm64.S`, `tools/build_unkernel.sh`) | Native 25-instruction ARM64 fiber context-switching host booting `unkernel.wasm` (Linux 7.3.8 + BusyBox) in `29.3 ms`. |
| **Freestanding C11** (`dist/clever_wasm.c`, `dist/clever_wasm.h`) | Single-file, `-ffreestanding -nostdlib` Wasm validator, fuel-metered VM, and AOT-to-C11 emitter. |
| **Self-Hosted Wasm** (`dist/clever_wasm.wasm`) | Zero-import WebAssembly module that validates and runs guest `.wasm` modules inside WebAssembly. |

---

## Assurance

- **Zero panics or traps** — `0` trap sites across both the ARM64 and x86_64 JITs (`@noabort(strict)`, `--require-noabort`, `CLEVER_TV=strict`).
- **Zero `unsafe`, zero heap** — `0` `unsafe` blocks and `0` allocator calls (`malloc`/`calloc`/`realloc`/`free`) in generated C.
- **300 formal proofs** — `128` VM/validator + `110` ARM64 JIT + `43` x86_64/VEX/BMI2/AVX2/AVX-512 EVEX + `19` Wasm 3.0 multi-memory/memory64 BV laws (`0` failed, `0` vacuous).
- **Spec, Fuzz & Real-World Validation** — `63,583` official `WebAssembly/spec` and stack-switching assertions pass, `0` fail (`1,844` skipped with a reason), 250,000 `wasm-smith` modules per arch without a disagreement between interpreter, JIT, V8 and (x86_64) Wasmtime, one [open ARM64 JIT bug](VERIFICATION.md#open-bug-arm64-select-on-a-phi) found by the generated-program suite, `1,321` Wago corpus binaries (`0` crashes), `152/152` `wasm.fyi` + `152/152` `ocorp`, and real Linux 7.3.8 (`15,849/15,849` native functions).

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

# WASI runner: modules (Preview 1) and components (Preview 2) are told apart automatically
tools/build_cli.sh
out/clever-wasm run --dir ./data::/data app.wasm arg1 arg2
out/clever-wasm run --invoke 'ns:pkg/api#greet' component.wasm -- '"world"'
python3 tests/conformance/test_wasi_p2.py
```

### C11 Embedding (`dist/clever_wasm.h`)

```c
#include "dist/clever_wasm.h"

static uint64_t vm_buf[1 << 20];    // workspace: load returns 22 if the module needs more
static uint8_t  guest_mem[1024 * 1024];

uint32_t rc = clever_wasm_validate(wasm_bytes, wasm_len);
rc = clever_wasm_load(wasm_bytes, wasm_len, vm_buf, 1 << 20, guest_mem, sizeof(guest_mem));
uint32_t fn = clever_wasm_find_export(wasm_bytes, wasm_len, vm_buf, 1 << 20, (const uint8_t *)"fib", 3);

uint64_t args[1] = { 20 }, res[1] = { 0 };
rc = clever_wasm_call(vm_buf, 1 << 20, guest_mem, sizeof(guest_mem), fn, args, 1, 1, 1000000ULL, res, 1);
```

---

## Documentation

- **[`BENCHMARKS.md`](BENCHMARKS.md)** — Full 13-engine tables for Apple M5 Max and AMD EPYC Zen 5.
- **[`VERIFICATION.md`](VERIFICATION.md)** — Formal proofs, safety gates, differential conformance, fuzzing, and mutation testing.
- **[`docs/DESIGN.md`](docs/DESIGN.md)** — Workspace layout, validator specification, and trap codes.
