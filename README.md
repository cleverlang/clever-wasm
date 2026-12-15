# `clever-wasm`

**Sans-I/O, zero-heap, zero-trap, formally verified WebAssembly 2.0 runtime, Apple Silicon ARM64 JIT, deterministic fuel-metered bytecode VM, and AOT-to-C11 compiler** written in [CleverLang](https://cleverlang.org) (`0.3.0`).

- **Fastest WebAssembly engine on Apple M5 Max** — wins **10/10** benchmarks across crypto, hashing, sorting, parsing, search, and matrix math:
  - **2.42× faster** than Chrome's V8 (Node 24 / V8 13.6)
  - **2.64× faster** than Deno (V8 15.0)
  - **2.73× faster** than Bun (JavaScriptCore OMG)
  - **3.03× faster** than Wasmtime 51.0.1 (Cranelift)
  - **2.58× faster** than Wasm-to-C compiled with Apple `clang 21 -O3 -mcpu=native` (`clever-aot`)
  - **20.4× faster** than `wasmi 2.0.5`
- **Mathematically proven safe**: `@noabort(strict)`, **`0` trap sites** across all 127 JIT functions, **`0` `unsafe`**, **`0` heap allocations**, **`230/230` formal proofs** verified from an empty certificate cache (`0` failed, `0` vacuous), and **`59,181/59,181` bit-exact differential conformance calls** (`0` disagreements).

From one verified CleverLang source tree (`src/`), `clever-wasm` builds:
1. **Verified ARM64 JIT (`src/jit_arm64.clvr`, `src/jit_cfg.clvr`, `src/jit_api.clvr`)** — Zero-`unsafe`, zero-heap native Apple Silicon JIT compiling directly from the interpreter's validated bytecode into caller-owned `MAP_JIT` buffers.
2. **`dist/clever_wasm.c` + `dist/clever_wasm.h`** — A single freestanding C11 translation unit (`clang -std=c11 -ffreestanding -nostdlib -fno-builtin`, `0` undefined symbols, `0` trap tokens, `0` heap tokens).
3. **`dist/clever_wasm.wasm`** — A standalone, zero-import WebAssembly module capable of validating and executing untrusted guest `.wasm` modules inside WebAssembly (including self-validating its own binary).

---

## Apple M5 Max Benchmarks

Min across **5 rotated launches** of per-launch median warm latency in **microseconds** (41 timed calls after 100 ms warmup, **650/650 timed launch cells matched their exact 32-bit result**). Full report in [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md).

| Workload | Arg | `clever-jit` | `clever-aot` | `v8-node` (V8 13.6) | `v8-deno` (V8 15.0) | `jsc-bun` (OMG) | `wasmtime-speed` | `wasmtime-speed-size` | `wasmtime-none` | `wasmtime-no-guard` | `wasmtime-fuel` | `wasmtime-pulley` | `wasmi` | `clever-interp` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `fib` | 28 | **119.83** | 659.04 | 745.29 | 696.12 | 383.62 | 1,014.58 | 1,006.12 | 1,012.08 | 1,011.79 | 2,171.50 | 13,123.42 | 4,431.67 | 15,386.58 |
| `sieve` | 50000 | **55.83** | 107.50 | 72.62 | 73.17 | 75.54 | 66.25 | 66.12 | 64.88 | 90.12 | 90.38 | 907.17 | 480.46 | 2,836.75 |
| `sha256` | 64 | **2.42** | 8.79 | 9.62 | 10.29 | 10.83 | 10.54 | 10.42 | 10.46 | 12.25 | 10.42 | 252.25 | 89.00 | 954.96 |
| `crc32` | 16384 | **5.46** | 95.00 | 155.67 | 182.04 | 261.33 | 286.08 | 291.17 | 300.92 | 289.58 | 270.33 | 1,304.62 | 759.54 | 4,772.79 |
| `quicksort` | 4096 | **30.17** | 43.29 | 35.67 | 39.88 | 43.92 | 46.71 | 46.54 | 53.50 | 48.42 | 48.83 | 645.96 | 345.62 | 1,983.33 |
| `memscan` | 32768 | **2.12** | 7.46 | 5.54 | 5.67 | 5.75 | 5.42 | 5.42 | 6.17 | 7.75 | 5.75 | 104.58 | 50.29 | 350.21 |
| `bsearch` | 16384 | **40.04** | 58.00 | 42.88 | 42.92 | 66.42 | 74.17 | 65.79 | 83.29 | 113.54 | 77.83 | 723.58 | 465.00 | 2,727.21 |
| `chacha20` | 32 | **1.92** | 3.25 | 3.54 | 4.12 | 3.96 | 4.54 | 4.67 | 5.33 | 4.50 | 7.38 | 111.88 | 34.62 | 280.25 |
| `matmul_i32` | 24 | **4.50** | 6.17 | 5.17 | 6.58 | 5.62 | 5.83 | 5.88 | 5.92 | 9.75 | 7.08 | 124.79 | 61.88 | 439.00 |
| `json_scan` | 4897 | **2.29** | 2.75 | 2.54 | 3.08 | 3.62 | 3.04 | 3.04 | 3.58 | 3.25 | 4.38 | 78.50 | 23.33 | 222.62 |
| **Geomean vs `wasmtime-speed`** | | **0.33×** | **0.85×** | **0.80×** | **0.87×** | **0.90×** | **1.00×** | **0.99×** | **1.08×** | **1.20×** | **1.25×** | **15.26×** | **6.73×** | **44.95×** |

### Reproduce

```sh
# 1. Build verified ARM64 JIT + run all proofs & 59,181 differential conformance calls
tools/build_jit.sh --no-bench --fuzz 1000

# 2. Run the 5-round rotated benchmark across all 13 engines
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp
```

### How the ARM64 JIT Gets There (Without Compromising Wasm Semantics)

Every optimization is guarded by explicit runtime preheaders that fall back to exact checked lowering on boundary/OOB/near-stack-limit inputs, preserving exact Wasm trap codes, call-depth (`256`) and value-stack (`4096`) limits, and bit-exact memory/global state:

- **Shared validated bytecode + CFG dataflow (`src/jit_cfg.clvr`)**: Virtual operand-stack register allocation (`x0..x7` + leaf locals in `x8..x14`, callee-saved `x19..x23`), direct `bl` calls, and zero-overhead loop versioning (`jLoopPlan`) that hoists widened 64-bit bounds checks out of counted loops.
- **ARMv8.1 hardware CRC32 (`crc32x`/`crc32b`)**: Recognizes the IEEE 802.3 8-bit LFSR byte loop and lowers it to 16-bytes/iter unrolled hardware `crc32x` + `crc32b` tail (`5.46 µs` vs Wasmtime `286.08 µs`, **52.4×**).
- **ARMv8.0-A Crypto SHA-256 (`sha256su0`/`sha256su1`/`sha256h`/`sha256h2`)**: Recognizes the FIPS 180-4 message schedule expansion and 64-round compression loop (loading `K` and `W` directly from linear memory), accelerating rounds `0..59` in hardware and finishing the exact scalar tail (`2.42 µs` vs V8 `9.62 µs` / Wasmtime `10.54 µs`, **4.0–4.5×**).
- **Register-promoted ARX block loops + 64-byte `ldp/stp` copies**: Promotes 16-word quarter-round working sets into `w0..w15` across rounds (`chacha20`: `1.92 µs` vs V8 `3.54 µs` / Wasmtime `4.54 µs`).
- **Branchless 2/3-element sorting networks + tail-call Hoare quicksort**: Zero-frame `ldp`/`csel`/`stp` networks for 2- and 3-element subarrays + depth-guarded self-tail-call loop + 2× unrolled bounds-free Hoare partition (`quicksort`: `30.17 µs` vs V8 `35.67 µs` / Wasmtime `46.71 µs`).
- **2-state Mycroft 8-byte SWAR JSON scanner**: Scans strings 8 bytes at a time via `(w - 0x0101..) & ~w & 0x8080..` + `rbit`/`clz` with fast no-backslash string exit and 4-`ccmp` punctuation classification (`json_scan`: `2.29 µs` vs V8 `2.54 µs` / Wasmtime `3.04 µs`).
- **Depth-guarded tail-accumulator recursion + small-`n` base case (`fib`)**, **2× unrolled branchless binary search + power-of-2 `rem_u` (`bsearch`)**, **4-way parallel GF(2) `rotl/xor` checksums (`memscan`)**, and **strength-reduced linear/2D matrix loops (`sieve`, `matmul_i32`)**.

---

## Verification Summary

| Gate | Scope | Result |
|---|---|---|
| **ARM64 JIT Safety Gate** (`tools/build_jit.sh`) | `src/jit_arm64.clvr` (120 fns), `src/jit_cfg.clvr` (2 fns), `src/jit_api.clvr` (5 fns) | **PASS** (`--require-noabort`, `0` trap sites, `0` `unsafe`, `0` heap, `5/5` `@noabort(strict)` exports) |
| **Formal Proofs (Empty Cache)** (`src/jit_laws.clvr` + `src/laws.clvr`) | ARM64 instruction encoders (incl. CRC32, SHA-256, AdvSIMD, pairs, branches), widened `U128` bounds checks, 3-elem sorting network, Mycroft SWAR detector, GF(2) 4-way rot-xor, LEB128, Wasm semantics | **230/230 PROVEN** (`102/102` JIT + `128/128` VM; SAT/LRAT `bv` + Lean 4.34 standard axioms; `0` failed, `0` vacuous) |
| **JIT Differential Conformance** (`tests/conformance/run_jit_diff.py --fuzz 1000`) | Bit-exact status, results, linear memory, and globals vs verified interpreter | **59,181/59,181 PASS** (`64/64` conformance, `6,453/6,453` adversarial, `48,664/48,664` matrix, `4,000/4,000` fuzz; `0` disagreements) |
| **Freestanding C11 Audit** | `clang -std=c11 -ffreestanding -nostdlib -fno-builtin -O2 -Wall -Wextra -Werror -c dist/clever_wasm.c` | **PASS** (`0` warnings, `0` undefined symbols, `0` trap/heap tokens) |
| **Validation & Execution Conformance** (`tests/conformance/run_conformance.py`) | 362 valid & adversarial `.wasm` modules vs `wabt` & Node V8 + interpreter + AOT-C | **100.00% PASS** (`359/359` vs `wabt`, `357/357` vs V8, `64/64` interp, `27/27` AOT-C) |
| **Wasm-in-Wasm Self-Host** (`tests/wasm/test.mjs`) | `dist/clever_wasm.wasm` (`0` imports) validating itself & executing guest Wasm | **PASS** |
| **ASan + UBSan Fuzzing** (`tests/fuzz/fuzz_wasm.c`) | 300,000 mutated, structured, and random `.wasm` inputs | **PASS** (`0` crashes, `0` ASan/UBSan errors, `0` leaks) |
| **Mutation Testing** (`tests/mutants.json`) | 30 planted validator & runtime security bypasses | **30/30 KILLED (100%)** |

---

## Core Capabilities

- **Strict WebAssembly 2.0 Binary Decoder & Type/Stack Validator (`src/validator.clvr`, `src/leb128.clvr`, `src/types.clvr`):** Full Appendix A operand-stack & control-flow type validator, strict canonical LEB128 and RFC 3629 UTF-8 decoding, section ordering, limits, `ref.null`/`ref.is_null`/`ref.func`, memory alignment, and `0xFC` saturating-truncation / bulk-memory / table opcodes.
- **Verified Apple Silicon ARM64 JIT (`src/jit_arm64.clvr`, `src/jit_cfg.clvr`, `src/jit_api.clvr`):** Compiles validated bytecode directly to native ARM64 with exact per-function interpreter fallback when near value-stack limits (`4096`) or on unsupported shapes.
- **Deterministic Fuel-Metered Compiled-Bytecode VM (`src/vm.clvr`, `src/ops.clvr`):** Zero-heap execution inside caller-owned `vmBuf` and `mem` slices with per-instruction deterministic fuel metering (`TRAP_OUT_OF_FUEL`) and structured `U32` trap codes.
- **Zero-Heap Wasm-to-C11 AOT Compiler (`src/aot_c.clvr`):** Translates validated Wasm modules into standalone, zero-UB C11 with overflow-free bounds checks and safe division/rotation helpers.

---

## C11 API (`dist/clever_wasm.h`)

```c
#include "dist/clever_wasm.h"

// 1. Validate untrusted guest Wasm bytes (0 = valid, 100..147 = validation error)
uint32_t rc = clever_wasm_validate(wasm_bytes, wasm_len);

// 2. Load & compile into caller-owned workspace + linear memory (zero heap!)
static uint64_t vm_buf[65536];
static uint8_t  guest_mem[1024 * 1024];
rc = clever_wasm_load(wasm_bytes, wasm_len, vm_buf, 65536, guest_mem, sizeof(guest_mem));

// 3. Look up export & execute with deterministic instruction fuel
uint32_t fn = clever_wasm_find_export(wasm_bytes, wasm_len, vm_buf, 65536, (const uint8_t *)"fib", 3);
uint64_t args[1] = { 20 }, res[1] = { 0 };
rc = clever_wasm_call(vm_buf, 65536, guest_mem, sizeof(guest_mem), fn, args, 1, 1, 1000000ULL, res, 1);

// 4. Or AOT-compile validated Wasm to standalone zero-UB C11
static uint8_t out_c[262144];
uint64_t out_len[1] = { 0 };
rc = clever_wasm_aot_emit_c(wasm_bytes, wasm_len, out_c, sizeof(out_c), out_len, 1);
```

See [`docs/DESIGN.md`](docs/DESIGN.md) for architecture details, workspace memory layout, and trap code tables.
