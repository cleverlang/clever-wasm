# `clever-wasm`

**Sans-I/O, zero-heap, zero-trap, formally verified WebAssembly 2.0 binary validator, deterministic fuel-metered bytecode interpreter, and AOT-to-C11 compiler** written in CleverLang.

From one verified CleverLang source tree (`src/`), `clever-wasm` compiles to:
1. **`dist/clever_wasm.c` + `dist/clever_wasm.h`** — A single freestanding C11 translation unit (`clang -ffreestanding -nostdlib -fno-builtin`, `0` undefined symbols, `0` trap tokens, `0` heap tokens, `0` `brk`/`udf`/`ud2` trap instructions in `.o`).
2. **`dist/clever_wasm.wasm`** — A standalone, zero-import, zero-reachable-`unreachable` WebAssembly module (`213,920 B`) capable of validating and running untrusted guest `.wasm` modules inside WebAssembly (including self-validating its own binary).

---

## Core Capabilities

- **Strict WebAssembly 2.0 Binary Decoder & Type/Stack Validator (`src/validator.clvr`, `src/leb128.clvr`, `src/types.clvr`):**
  - Magic/version validation, strict canonical/overlong LEB128 decoding (`u32`, `i32`, `s33`, `i64`, `u64`), strict RFC 3629 UTF-8 validation (rejects overlong sequences, UTF-16 surrogates, `> U+10FFFF`).
  - Strict Wasm 2.0 section ordering (Type, Import, Function, Table, Memory, Global, Export, Start, Element, DataCount, Code, Data, plus Custom anywhere), duplicate export rejection, limits checks (`min <= max <= 65536`, max 1 memory), start signature check (`[] -> []`), constant expression validation, and DataCount/Data consistency.
  - Full Wasm 2.0 Appendix A operand-stack & control-flow type validator: polymorphic `Unknown` unreachable stack, multi-value block types (`0x40`, valtype, `s33` type index), `block`/`loop`/`if`/`else`/`end`, `br`/`br_if`/`br_table`, `call`/`call_indirect`, `return`, typed/untyped `select`, locals, global mutability, `ref.null`/`ref.is_null`/`ref.func` declaration checks, strict memory alignment (`2^align <= width`), and `0xFC` saturating-truncation / bulk-memory / table opcodes.
- **Deterministic Fuel-Metered Compiled-Bytecode VM (`src/vm.clvr`, `src/ops.clvr`):**
  - Mandatory validation gate before loading — untrusted bytecode never runs unvalidated.
  - Zero-heap execution inside caller-owned `vmBuf` workspace and `mem` linear memory slices.
  - Full `i32`/`i64` arithmetic, bitwise, masked shifts, rotations, `clz`/`ctz`/`popcnt`, comparisons, conversions, sign extensions, all narrow/wide linear memory loads/stores, `memory.size`/`grow`/`copy`/`fill`, globals, locals, active data/element segments, `start` functions, and `call_indirect` with canonical structural type matching.
  - **Per-instruction deterministic fuel metering** guarantees termination on infinite loops (`TRAP_OUT_OF_FUEL`). All runtime traps (`div_by_zero`, `INT_MIN / -1`, OOB memory, stack overflow, indirect call errors) return structured `U32` status codes without ever crashing the host.
- **Zero-Heap Wasm-to-C11 AOT Compiler (`src/aot_c.clvr`):**
  - Translates validated numeric/loop/memory/call Wasm modules into standalone, zero-UB C11 with inline overflow-free memory bounds checks and safe division/rotation helpers.

---

## Verification Summary

| Gate | Scope | Result |
|---|---|---|
| **Mechanical Artifact Gate** (`clever-gate --check-obj`) | `dist/clever_wasm.c` + `dist/clever_wasm.wasm` + repo hygiene | **PASS** (`0` trap tokens, `0` heap tokens, `0` `.o` `brk`/`udf`/`ud2`, `0` Wasm imports, `0` reachable Wasm traps, `0` `unsafe`) |
| **Freestanding C11 Audit** | `clang -std=c11 -ffreestanding -nostdlib -fno-builtin -O2 -c` | **PASS** (`0` warnings, `0` undefined symbols) |
| **Formal Proofs** (`clever prove src/laws.clvr`) | LEB128 roundtrips/overlong, `U128`-exact memory bounds, `i32`/`i64` ops & `INT_MIN/-1` trapping edges, stack/fuel bounds, validator soundness | **128/128 PROVEN** (`126` Clever SAT/LRAT kernel + `2` Lean 4.34 standard-axiom proofs, `0` vacuous) |
| **Validation Conformance** (`tests/conformance/run_conformance.py`) | 362 valid & adversarial `.wasm` modules vs `wabt` (`wasm-validate`) & Node V8 | **100.00%** (`359/359` vs `wabt` excl. 3 known `wabt 1.0.34` spec quirks; `357/357` vs V8 Wasm 2.0) |
| **Execution Conformance** | 64 interpreter cases vs V8 & Rust `wasmi 0.40` + 27 AOT-C cases (`clang -O3`) + fuel exhaustion | **100.00% PASS** (`64/64` interp, `27/27` AOT-C) |
| **Wasm-in-Wasm Self-Host** (`tests/wasm/test.mjs`) | `dist/clever_wasm.wasm` (`0` imports) inside Node.js validating itself & running guest Wasm | **PASS** (self-validates its own 213 KB binary + runs `fib`, memory, OOB, `INT_MIN/-1`, fuel halt) |
| **ASan + UBSan Fuzzing** (`tests/fuzz/fuzz_wasm.c`) | 300,000 mutated, structured, and random `.wasm` inputs across validator, VM, and AOT-C | **PASS** (`0` crashes, `0` ASan/UBSan errors, `0` leaks, `0` hangs) |
| **Mutation Testing** (`clever-mutate`, `tests/mutants.json`) | 30 planted validator & runtime security bypasses | **30/30 KILLED (100%)** (`0` survived, `0` invalid) |

---

## Benchmark Highlights

Measured on Linux x86_64 (`Intel Xeon @ 2.80GHz`, quiet host). Full tables, raw logs, and honest analysis of wins and losses are in [`BENCHMARKS.md`](BENCHMARKS.md):

- **Validation (`small_fib`, 61 B):** `2.19 us` vs `wasmi` `3.05 us` (**0.72x Win**) / `wasmtime` `2.27 us` (**0.96x Tie**). On medium/large modules (`852 B` – `214 KB`), `clever-wasm` is `2.2x–5.4x` slower than `wasmi`/`wasmtime` (`wasmparser`).
- **AOT-C (`clang -O3`) vs `wasmtime 28` (Cranelift JIT):** **6 Wins, 1 Loss** across 7 kernels (`0.25x` on `crc32`, `0.69x` on `sieve`, `0.70x` on `memscan`, `0.89x` on `fib`, `0.94x` on `sha256`/`bsearch`; `1.11x` loss on `quicksort`).
- **Fuel-Metered Interpreter vs `wasmi 0.40`:** `12.4x–31.3x` slower (honest architectural trade-off: stack-based `@noabort(strict)` VM with per-instruction fuel metering and checked workspace accesses vs `wasmi`'s unmetered register-based tail-call threaded VM).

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
