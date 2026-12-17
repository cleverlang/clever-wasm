<p align="center">
  <img alt="clever-wasm — Formally verified WebAssembly JIT for Apple Silicon & AMD Zen 5" src="docs/banner.png" width="100%">
</p>

**`clever-wasm`** (`v0.1.0-preview`) is a formally verified WebAssembly 2.0/3.0 runtime written in [CleverLang](https://cleverlang.org) — shipping unified Tier-2 SSA native **ARM64** and **x86_64 (AVX2 / AVX-512)** JITs, a deterministic fuel-metered bytecode interpreter, a strict Wasm validator, an AOT-to-C11 compiler, a WASI Preview 1 & Component Model / Preview 2 CLI, and **CleverBox** (running real Linux 7.3.8 `unkernel.wasm` + Omarchy Arch/Hyprland with hardware Apple Metal 3D GPU across 4 execution modes) from one zero-`unsafe`, zero-heap source tree.

---

## Benchmarks

Pure general-purpose compilation (zero benchmark-specific matchers, strict IEEE-754, zero FMA contraction).

### Official `wasm.fyi` 152-Workload Suite (Apple M5 Max & AMD EPYC Zen 5)

| Chip | `cleverWASM` Pass | Steady GM | vs Rivals (Steady) | Compile GM | Peak RSS Med |
|---|---:|---:|---|---:|---:|
| **AMD EPYC Zen 5 (x86_64)** *(idle pinned, `5×10`)* | **152/152** *(+152/152 `ocorp`)* | **`213.59 µs`** *(unseen `ocorp`: **`215.18 µs`**, `+0.74%` gap)* | **`-21.1%` faster than V8 TurboFan** (`270.69 µs`), **`-31.6%` faster than Wasmtime 51** (`312.20 µs`), **`-38.4%` faster than Wago** (`346.78 µs`), **`-63.0%` faster than wazero** (`577.87 µs`) | **`4.63 ms`** *(3.5× < V8)* | **`7.77 MiB`** *(8.4× < V8)* |
| **Apple M5 Max (ARM64)** *(quiet `5×10` baseline + Tier-A)* | **152/152** *(+152/152 `ocorp`)* | **`169.23 µs`** *(pre-Tier-A quiet; `174.22 µs` `ocorp`)* | **`-13.25%` vs V8 TurboFan** (`195.06 µs`, `118W/34L`, **11/11 categories**), **`-16.34%` vs Apple JSC OMG** (`202.28 µs`, `133W/19L`, **11/11 categories**), **`-38.2%` vs `wasm2c` Clang 21 `-O3`**; Tier-A adds `brotli -77.4%`, `host-to-wasm -69%`, `wasm-to-host -53%`, `snappy -55.5%`, `flate2 -54.5%`, `lz4-flex -53.5%`, `toml -44.4%` | **`3.75 ms`** *(2.9× < V8)* | **`7.05 MiB`** *(7.8× < V8)* |

### Real Linux 7.3.8 (`unkernel.dev`) + Omarchy Desktop on Apple Metal 3D ([`docs/CLEVERBOX_4MODE.md`](docs/CLEVERBOX_4MODE.md))
- **CleverBox.app** runs real Arch Linux ARM64 (Omarchy + Hyprland) across **4 live-switchable execution modes**, all drawing real guest OpenGL via `Mesa virgl → ANGLE → Apple Metal` (`101–120` guest FPS at Retina 120 Hz):
  1. **Wasm Turbo** (`unkernel.wasm` + `kwemu` on `clever-wasm` Tier-2 JIT): boots Linux 7.3.8 in **`29.3 ms`** (**4.90× faster than Node/V8** at `2.08×` lower RSS), Geekbench 6 **`364` SC / `1,586` MC**, **`117 FPS`** Metal 3D (`2.4 s` mode switch).
  2. **ARM64 SFI** (direct ARM64-to-ARM64 software sandbox — drops `kwemu`, zero QEMU): Geekbench 6 **`1,200` SC / `5,467` MC** (**3.4× faster**), **`120 FPS`** Metal 3D.
  3. **AOT Zero-JIT** (Wasm2C + AOT-compiled `libvirgl_aot.a`): **`0 PROT_EXEC · 0 MAP_JIT`** (live kernel VM-region audit), **`101 FPS`** Metal 3D (`1.7 s` mode switch).
  4. **Hypervisor** (native ARM64 Linux 7.3.9 in `Hypervisor.framework`): **`4.2 s`** cold boot to full Hyprland desktop, **`120 FPS`** Metal 3D.

### Libsodium 96-Test Cryptographic Suite (Zen 5, `lime1`)
- **`106/106` modules (`12,607/12,607` functions) 100% native**, **beating `Wasmtime 48.0.11` (`1.790×` vs `1.943×` native = 1.085× faster)** — including `secretbox_easy2` (**1.68×**), `box_easy2` (**1.56×**), `kem` (**0.84×**), `kem_mlkem768` (**0.89×**), `pqsign_mldsa44` (**0.91×**), and `pwhash_scrypt` (**0.93× native**).

### Core 10-Workload Suite
- **`clever-jit` is #1 on both Apple M5 Max (`0.69×` Wasmtime 51, `10W / 0T / 0L` undefeated — `chacha20 2.08 µs`, `crc32 107.29 µs`, `fib 514.25 µs`, `sieve 46.25 µs`) and AMD EPYC Zen 5 (`0.79×` Wasmtime)** — faster than Wasmtime, Bun (JSC), Deno (V8), and Chrome V8 (Node).

<p align="center">
  <img alt="clever-wasm Apple M5 Max and AMD EPYC Zen 5 speedup vs Wasmtime, V8, Deno, and Bun" src="docs/charts/m5max-zen5.png" width="100%">
</p>

Full **`wasm.fyi` 152-workload**, **Linux 7.3.8 `unkernel`**, **13-engine**, and **RAM** tables & reproduction steps: **[`BENCHMARKS.md`](BENCHMARKS.md)** · raw reports: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md) · [`bench_latest/RESULTS_ZEN5.md`](bench_latest/RESULTS_ZEN5.md).

---

## What It Ships

| Artifact | What it is |
|---|---|
| **Unified Tier-2 ARM64 JIT** (`src/ir_*.clvr`, `src/arm64_*.clvr`) | Native Apple Silicon SSA WebAssembly JIT with NEON loop/bulk-memory vectorization, latch-first scheduling, direct leaf ABI & guarded inlining — zero `unsafe`, zero heap, zero trap sites (Tier-1 retired, `-22,215` lines). |
| **Unified Tier-2 x86_64 JIT** (`src/ir_*.clvr`, `src/x86_64_*.clvr`) | Native Linux x86_64 / AMD Zen 5 SSA JIT with BMI2, AVX2 & strict IEEE-754 AVX-512 — zero `unsafe`, zero heap, zero trap sites. |
| **SIMD128 JIT** (`src/jit_simd128_{core,arm64,x86_64}.clvr`) | Native NEON and AVX2 / AVX-512 code for every `0xFD` `simd128` and `relaxed-simd` instruction, bit-exact with the interpreter (canonical NaNs, no fused multiply-add) — zero `unsafe`, zero heap, zero trap sites, `52` BV laws (`src/jit_simd128_laws.clvr`). |
| **Wide-arithmetic JIT** (`src/jit_wide_arith.clvr`) | Native `ADDS`/`ADC`, `SUBS`/`SBC`, `MUL` + `UMULH`/`SMULH` (ARM64) and `ADD`/`ADC`, `SUB`/`SBB`, `MULX`, `IMUL` (x86_64) for the four Wasm 3.0 wide-arithmetic instructions, with results written straight into the destination locals' registers — zero `unsafe`, zero heap, zero trap sites, `16` BV laws (`src/jit_wide_laws.clvr`). |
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
- **1,640 formally certified laws** across all **31/31** `src/*.proofs.json` files (CaDiCaL LRAT `bv` + Lean 4; `0` failed, `0` vacuous, `0` guard-never-true).
- **Spec, Fuzz & Real-World Validation** — `63,583` official `WebAssembly/spec` and stack-switching assertions pass, `0` fail (`1,844` skipped with a reason), `121,371 / 121,371` combined ARM64 diff-fuzz calls (`0` disagreements), 250,000 `wasm-smith` modules per arch (`0` disagreements vs interpreter, V8, and x86_64 Wasmtime), `1,321` Wago corpus binaries (`0` crashes), `152/152` `wasm.fyi` + `152/152` `ocorp` = **304/304 bit-exact**, and real Linux 7.3.8 (`15,849/15,849` native functions) + Omarchy desktop across 4 execution modes.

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

- **[`BENCHMARKS.md`](BENCHMARKS.md)** — Full `wasm.fyi`, `unkernel`, `libsodium`, and 13-engine tables for Apple M5 Max and AMD EPYC Zen 5.
- **[`VERIFICATION.md`](VERIFICATION.md)** — Formal proofs (`1,640` laws), safety gates, differential conformance, fuzzing, and mutation testing.
- **[`docs/CLEVERBOX_4MODE.md`](docs/CLEVERBOX_4MODE.md)** — CleverBox 4-mode Omarchy Linux + hardware Apple Metal 3D GPU (`Wasm`, `SFI`, `Hypervisor`, `AOT Zero-JIT`).
- **[`docs/UNKERNEL.md`](docs/UNKERNEL.md)** & **[`docs/OMARCHY.md`](docs/OMARCHY.md)** — Native Linux 7.3.8 `unkernel.wasm` fiber host, `kwemu` JIT bridge, and ARM64 SFI sandbox.
- **[`docs/DESIGN.md`](docs/DESIGN.md)** — Workspace layout, validator specification, and trap codes.
